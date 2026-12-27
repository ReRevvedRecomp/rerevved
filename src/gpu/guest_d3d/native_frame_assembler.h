#pragma once

#include "gpu/completion/completion_ledger.h"
#include "gpu/d3d12/native_render_frame.h"
#include "guest_render_capture.h"
#include "native_draw_dispatch.h"
#include "native_draw_hit.h"
#include "resolve_surface_registry.h"
#include "scene_input_epoch.h"
#include "solid_draw_adapter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

struct NativeFrameSwap
{
    std::uint64_t sequence = 0;
    // NativeDrawDispatcher::NumberedThrough at the swap; every draw numbered
    // through it must have been recorded before the epoch closes.
    std::uint64_t                  numberedThrough     = 0;
    std::uint32_t                  frontbufferVirtual  = 0;
    std::uint32_t                  frontbufferPhysical = 0;
    std::array<std::uint32_t, 6>   fetch{};
    std::uint32_t                  textureFormat = 0, colorSpace = 0, width = 0, height = 0;
    std::array<std::uint32_t, 256> gammaTable{};
    bool                           gammaAssumed = false;
};

enum class NativeFrameStatus : std::uint8_t
{
    Complete,    // every submission admitted and nothing assumed; needs the hooked resolve, clear and gamma
    Provisional, // every submission admitted over an assumed clear, resolve or gamma table
    Partial,     // skip mode dropped raster-only draws or presented-target clears; never acceptance output
    Empty,
    Failed,  // nothing was submitted, and the session stays failed
    Stopped, // the completion source is closing; nothing was submitted and nothing failed
};

const char* NativeFrameStatusName(NativeFrameStatus status) noexcept;

struct NativeFrameCoverage
{
    std::uint64_t                                     attempted = 0, admitted = 0;
    std::array<std::uint64_t, kNativeDrawReasonCount> skipped{}, rejected{};
};

struct NativeFrameAssumptions
{
    bool clearAssumed   = false;
    bool impliedResolve = false;
    bool gammaAssumed   = false;
};

struct NativeSpanResolve
{
    std::uint64_t    mark = 0, textureId = 0;
    GuestResolveCopy copy;
};

struct NativeCompletionSpan
{
    std::uint64_t                    epoch = 0, firstSequence = 0, lastSequence = 0;
    NativeFrameStatus                status = NativeFrameStatus::Empty;
    NativeFrameCoverage              coverage;
    NativeFrameAssumptions           assumptions;
    std::optional<NativeRenderFrame> frame;
    bool                             segment     = false;
    std::uint64_t                    resolveMark = 0;
    std::optional<GuestResolveCopy>  guestResolve;
    std::vector<NativeSpanResolve>   resolves;
};

// A closing source returns kNativeCompletionClosing and stops the assembler
// without failure.
inline constexpr std::string_view kNativeCompletionClosing = "closing";

// Safe from any thread, once each.
class IHeldGuestImage
{
public:
    virtual ~IHeldGuestImage()                                = default;
    virtual completion::GuestImageTake Encode() const         = 0;
    virtual std::uint64_t              Bytes() const noexcept = 0;
};

class INativeCompletionSource
{
public:
    virtual ~INativeCompletionSource()                                          = default;
    virtual std::uint64_t Submit(NativeCompletionSpan span, std::string& error) = 0;

    // Called before cutting a segment, serialized with Submit by the assembler.
    // False leaves the epoch intact for a later flush or final swap.
    virtual bool ReadyForSegment() const
    {
        return true;
    }

    virtual std::uint64_t Completed() const = 0;

    virtual completion::GuestImageTake TakeGuestImage(std::uint64_t)
    {
        return {};
    }

    virtual completion::GuestImageTake HoldGuestImage(std::uint64_t opMark, std::shared_ptr<const IHeldGuestImage>& held)
    {
        held.reset();
        return TakeGuestImage(opMark);
    }

    virtual completion::GuestImageTake PeekGuestImage(std::uint64_t, std::chrono::milliseconds)
    {
        return {};
    }

    // No image at or below opMark will be taken.
    virtual void DiscardGuestImagesThrough(std::uint64_t opMark)
    {
        static_cast<void>(opMark);
    }

    virtual bool WaitFor(std::uint64_t value, std::chrono::milliseconds timeout) = 0;

#if REREVVED_DEVELOPER
    virtual bool HostStampsFor(std::uint64_t value, completion::HostStamps& out) const
    {
        static_cast<void>(value);
        static_cast<void>(out);
        return false;
    }
#endif
};

// Spans without a frame complete at submission; a span with draws to render is refused, so no admitted
// draw is ever reported complete.
class CpuCompletionSource final : public INativeCompletionSource
{
public:
    std::uint64_t Submit(NativeCompletionSpan span, std::string& error) override;
    std::uint64_t Completed() const override;
    bool          WaitFor(std::uint64_t value, std::chrono::milliseconds timeout) override;

private:
    std::atomic<std::uint64_t> completed{ 0 };
};

struct NativeAssembledFrame
{
    std::uint64_t                    epoch = 0, swapSequence = 0, firstSequence = 0, lastSequence = 0;
    NativeFrameStatus                status = NativeFrameStatus::Failed;
    NativeFrameCoverage              coverage;
    NativeFrameAssumptions           assumptions;
    std::string                      detail;
    std::optional<NativeRenderFrame> frame;
    std::uint64_t                    hostFence = 0;
};

using NativeFrameDrawBuilder = std::function<bool(const NativeDrawSubmission&, NativeDrawReplayRecipe&, std::string& detail)>;

// Coverage requires every sample to be written without pixel kill; alphaOne
// proves SRC_ALPHA/INV_SRC_ALPHA replaces the target.
struct NativeFrameDrawCover
{
    NativeDrawReplayScissor rect;
    bool                    alphaOne = false;

    NativeFrameDrawCover(NativeDrawReplayScissor covered = {}, bool one = false)
    : rect(covered)
    , alphaOne(one)
    {
    }
};

using NativeFrameDrawCoverage = std::function<std::optional<NativeFrameDrawCover>(const NativeDrawSubmission&, const NativeDrawReplayRecipe&)>;

using NativeFrameDrawCoverageWords = std::function<std::optional<NativeFrameDrawCover>(const NativeDrawReplayRecipe&, std::uint32_t g, const GuestWordReader&)>;

// Decoded positions are reported raw because recipes carry executable shaders,
// not a CPU position transform. Omitted pixel constant vectors are all zero.
std::string DescribeNativeDrawVisibility(const NativeDrawSubmission& submission, const NativeDrawReplayRecipe& draw);

struct NativeDrawShaderWords
{
    std::string vertex, pixel;
};

using NativeDrawShaderReader = std::function<bool(const NativeDrawSubmission&, NativeDrawShaderWords&, std::string& error)>;

inline constexpr std::size_t kNativeMirroredReadBytes = std::size_t(1) << 20;
// Below this size the copies saved do not pay for the extra mirror entries and watched pages.
inline constexpr std::size_t kNativeMirroredReadMinBytes = std::size_t(64) << 10;
// Swaps a mirrored read range may go unread before it is dropped: ten seconds at 60 swaps a second.
inline constexpr std::uint64_t kNativeMirroredReadIdleSwaps = 600;

struct NativeFrameAssemblerConfig
{
    NativeDrawMode               mode = NativeDrawMode::Strict;
    NativeFrameDrawBuilder       build;
    NativeFrameDrawCoverage      coverage;
    NativeFrameDrawCoverageWords coverageWords;
    // Needs surfaces and readTarget, and coverageWords with coverage.
    bool splitHits = false;
    // Requires splitHits. A nonzero hitDirectAdmitVerify also builds every Nth such hit the draft's way and
    // takes that recipe when the two differ.
    bool          hitDirectAdmit       = false;
    std::uint32_t hitDirectAdmitVerify = 0;
    // Requires hitDirectAdmit. A nonzero prepareAudit has the draw worker prepare every Nth hit another
    // thread prepared again and take its own answer when the two differ.
    bool          drainHelp       = false;
    bool          prepareWorker   = false;
    std::uint32_t prepareAudit    = 0;
    bool          uiFastAdmission = false;
    // Not owned and must outlive the assembler; null returns frames to the caller.
    INativeCompletionSource*                completion         = nullptr;
    bool                                    readback           = false;
    bool                                    resolveGraph       = false;
    bool                                    eagerGraphSegments = false;
    bool                                    eagerFlushThread   = false;
    std::function<void()>                   helperStopping;
    bool                                    reserveSurfaceBinding    = false;
    bool                                    reserveAssembledSurfaces = false;
    std::shared_ptr<ResolveSurfaceRegistry> surfaces;
    // The renderer views guest-word resolve textures as Rgba8 or Rgb10a2
    // (NativeRendererD3D12::CastableGuestWordTextures); without it a packed destination does not bind.
    bool castableGuestWords    = false;
    bool adoptGammaWithoutWork = false;
    bool timing                = false;
    // A range becomes eligible for eviction after this many idle swaps; each sweep removes at most
    // kMirrorSweepPops entries. A buffer a family still holds lives on until its last holder lets go.
    std::uint64_t mirroredReadIdleSwaps = kNativeMirroredReadIdleSwaps;
    // Resolve images held for the ledger at once; a take beyond is written when taken.
    std::size_t heldImageLimit       = 128;
    std::size_t mirroredReadMinBytes = kNativeMirroredReadMinBytes;
    // GuestWrote, HostWrote, and GuestImageWritten must report every writer
    // before mirrored reads stop comparing.
    std::function<bool(std::uint32_t physical, std::uint32_t length)>                         watchMirror;
    std::function<void(unsigned, const NativeDrawSubmission&, const NativeDrawReplayRecipe&)> observeDraw;
    GuestWordReader                                                                           readTarget;
    using TargetView = std::function<std::span<const std::uint8_t>(std::uint32_t address, std::uint32_t size)>;
    TargetView viewTarget;
    // The same function as viewTarget when it is a plain one, set with it, which the scene lane calls without
    // the function object. Null where viewTarget is set to something else.
    std::span<const std::uint8_t> (*viewTargetDirect)(std::uint32_t address, std::uint32_t size) = nullptr;
    NativeDrawShaderReader readShaders;
    // Under assembler lock, arm one-shot guest write at scanout/resolve
    // record. GuestWrote never takes that lock. Without notice, unseen writes
    // stay unmodeled.
    std::function<void(std::uint32_t physical, std::uint32_t length)> watchWrites;
    // Host writes outside guest stores run under assembler locks and may take
    // only locks not held around assembler calls.
    std::function<void(std::uint64_t begin, std::uint64_t end, bool resolve)> resourceWritten;
};

// Counter names of the NativeResolvedTextureMiss alias refusals, in enum order: alias_miss_<name>.
inline constexpr std::array<const char*, 8> kNativeAliasMissNames{ "form", "coverage", "written", "superseded", "retired", "packing", "reset", "offscreen" };

// Counter names of the fetch conditions a form miss failed, in the order ResolveSurfaceForm checks them;
// the first failing one counts: alias_form_<name>.
inline constexpr std::array<const char*, 14> kNativeAliasFormNames{ "format", "type", "base", "endian", "pitch", "size", "stacked", "dimension", "signed", "exp_bias", "mip", "border", "packed_mips", "swizzle" };
static_assert(kNativeAliasFormNames.size() == kResolveSurfaceFormConditions, "the surface view rule counts its refusals under the alias form names");

// Each Swap yields one result; Failed submits no span and ends the session even
// in skip mode.
struct NativeResolveGraphStats
{
    std::uint64_t continuations              = 0;
    std::uint64_t replays                    = 0;
    std::uint64_t notReady                   = 0;
    std::uint64_t signed16                   = 0;
    std::uint64_t noSource                   = 0;
    std::uint64_t swapBatch                  = 0;
    std::uint64_t eagerPosted                = 0;
    std::uint64_t eagerFlushes               = 0;
    std::uint64_t lookupFlushUnposted        = 0;
    std::uint64_t lookupFlushPosted          = 0;
    std::uint64_t lookupFlushNs              = 0;
    std::uint64_t eagerTerminalPosted        = 0;
    std::uint64_t lookupFlushPresentedSingle = 0, lookupFlushPresentedAssembled = 0;
    std::uint64_t lookupFlushOtherSingle = 0, lookupFlushOtherAssembled = 0;
    std::uint64_t reserved = 0, reservedPresented = 0, reservedSource = 0, reserveCuts = 0, reserveGuards = 0, reserveSwapSplits = 0;
    std::uint64_t reserveRefusedCensus = 0, reserveRefusedNoHelper = 0;
    std::uint64_t reserveRefusedAssembled = 0, reserveRefusedNotPosted = 0, reserveRefusedTiledClear = 0;
    std::uint64_t reservedAssembled = 0, reservedAssembledRefused = 0;
    // ResolvedTexture refusals by kNativeAliasMissNames; a fetch no resolve
    // covers, or one not admitted to the graph, counts in none.
    std::array<std::uint64_t, kNativeAliasMissNames.size()> aliasMisses{};
    std::array<std::uint64_t, kNativeAliasFormNames.size()> aliasForms{};
    bool                                                    castable = false;
};

class GuestReadTemplates;
struct GuestReadSnapshot;

struct UiHitCheck;

class NativeFrameAssembler final : public completion::IDrawCompletion, public IGuestRenderSink
{
public:
    explicit NativeFrameAssembler(NativeFrameAssemblerConfig config);
    ~NativeFrameAssembler() override;

    NativeFrameAssembler(const NativeFrameAssembler&)            = delete;
    NativeFrameAssembler& operator=(const NativeFrameAssembler&) = delete;

    // Its hooks capture this, so the assembler outlives that dispatcher and any hook still in flight,
    // including after a timed-out RemoveNativeDrawDispatcher.
    void          Attach(NativeDrawDispatchConfig& dispatch);
    std::uint64_t NumberOperation();

    void Began(const NativeDrawSubmission& submission) noexcept;
    void BeganHit(const NativeDrawSubmission& submission, NativeDrawHit& hit) noexcept;
    void JoinHit(NativeDrawHit& hit, NativeDrawHitPrepared& prepared) noexcept;
    void PrepareHit(const NativeDrawHit& hit, const NativeDrawHitPrepared& prepared, NativeDrawHitResult& out) noexcept;
    enum class LaneBegin : std::uint8_t
    {
        Ready,
        Mode,
        Draft,
        Target,
        EndedSet, // an untiled multi-target draw: Began checks the ended set, which drains first
    };
    // Anything but Ready changes nothing.
    LaneBegin                       BeginLane(const NativeDrawSubmission& submission) noexcept;
    bool                            LaneDecoded() const noexcept;
    void                            ReplayLaneQueries(const SceneQueryCounts& counts) noexcept;
    void                            AbandonLane() noexcept;
    bool                            FinishLane(NativeDrawHit& hit, const NativeDrawSubmission& submission) noexcept;
    void                            RejectLane() noexcept;
    void                            Committed(const NativeDrawSubmission& submission) noexcept;
    std::optional<NativeDrawReason> Admit(const NativeDrawSubmission& submission) const noexcept;
    std::uint64_t                   Recorded(const NativeDrawSubmission& submission, std::optional<NativeDrawReason> verdict, std::string* refusal = nullptr) noexcept;
    std::uint64_t                   Clear(const GuestClear& clear, std::string& error) override;
    std::uint64_t                   Resolve(const GuestTarget& target, const GuestResolveCopy& copy, bool frontbuffer, bool& partial, std::string& error) override;
    void                            ClearUnreadable(const std::optional<GuestTarget>& decoded) override;
    void                            ResolveUnmodeled(const std::optional<GuestResolveCopy>& copy) override;
    bool                            ScanoutCandidate(const GuestTarget& target, const GuestResolveCopy& copy) const override;
    void                            DeviceAcquired() noexcept override;
    // Safe from any thread, including a memory access handler. It also ends the watch of any mirrored
    // read the range overlaps.
    void GuestWrote(std::uint32_t physical, std::uint32_t length) noexcept;
    // End the watch of mirrored reads the ledger's host write overlaps; while
    // one is between them, no mirrored read is watched again, so none is
    // trusted over bytes the write may not have reached.
    void                                           HostWriting(std::uint32_t physical, std::uint32_t length) noexcept override;
    void                                           HostWrote(std::uint32_t physical, std::uint32_t length) noexcept override;
    static std::pair<std::uint32_t, std::uint32_t> WriteNotice(void* context, std::uint32_t physical, std::uint32_t length, bool exact) noexcept;

    struct ReadResolvedTrace
    {
        bool          overlapped = false, flushed = false;
        std::uint64_t mark = 0, begin = 0, end = 0;
        std::uint64_t lockNanoseconds = 0;
    };

    bool              ReadResolved(std::uint32_t                                     address,
                                   std::uint32_t                                     size,
                                   const std::function<std::vector<std::uint8_t>()>& read,
                                   std::vector<std::uint8_t>&                        bytes,
                                   std::string&                                      error,
                                   ReadResolvedTrace*                                trace = nullptr);
    bool              ReadResolved(std::uint32_t                                         address,
                                   std::uint32_t                                         size,
                                   const std::function<std::span<const std::uint8_t>()>& view,
                                   GuestBytes&                                           bytes,
                                   std::string&                                          error,
                                   ReadResolvedTrace*                                    trace = nullptr);
    ReadResolvedTrace ProbeResolved(std::uint32_t address, std::uint32_t size) const;
    // A view is empty over an unwritten resolve image; callers validate earlier
    // bytes by reading again.
    std::span<const std::uint8_t> ViewResolved(std::uint32_t address, std::uint32_t size, const std::function<std::span<const std::uint8_t>()>& view) const;
    static constexpr std::size_t  kMirroredReadBytes = kNativeMirroredReadBytes;

    std::optional<NativeResolvedTexture> ResolvedTexture(const std::array<std::uint32_t, 6>& fetch, std::uint64_t opMark, NativeResolvedTextureMiss& miss) noexcept;

    struct ReadMirrorStats
    {
        std::uint64_t                               hits = 0, misses = 0, hitBytes = 0, missBytes = 0;
        std::uint64_t                               watchedHits = 0, watchedHitBytes = 0;
        std::uint64_t                               retainedBytes = 0;
        std::uint64_t                               mapped = 0, ordered = 0;
        static constexpr std::array<std::size_t, 4> kSmallReadLimits{ std::size_t(4) << 10, std::size_t(64) << 10, std::size_t(256) << 10, kMirroredReadBytes };
        std::array<std::uint64_t, 4>                smallReads{}, smallBytes{};
    };

    ReadMirrorStats ReadMirror() const;
    void            SeamReadMirror(std::size_t bytes) noexcept;
    void            SeamFailMirrorOrderInsert(bool fail) noexcept;

    // True when no helper runs or its loop returned by the deadline; the destructor still joins the
    // thread. Irreversible.
    bool StopFlushWorker(std::chrono::steady_clock::time_point deadline);

    // For a close after the guests stopped and the flush worker stopped: no reader is left for the images.
    // An image still being taken is left alone. `ok` is false when a hold could not be released.
    // `failedWrites` counts held images that failed to encode or write, whose debt was retired then.
    struct HeldRelease
    {
        bool          ok           = true;
        std::size_t   released     = 0;
        std::uint64_t failedWrites = 0;
    };

    HeldRelease ReleaseHeldImages() noexcept;

    NativeAssembledFrame       Swap(const NativeFrameSwap& swap) noexcept;
    std::optional<std::string> Failure() const;
    bool                       Stopped() const;

    completion::DrawFlush      FlushThrough(std::uint64_t sequence) override;
    std::uint64_t              Completed() const override;
    completion::GuestImageTake TakeGuestImage(std::uint64_t opMark) override;
    void                       DiscardGuestImagesThrough(std::uint64_t opMark) override;
    void                       GuestImageWritten(std::uint64_t opMark) override;
    void                       GuestImageSkipped(std::uint64_t opMark) override;
    void                       BindGuestImageDebt(std::shared_ptr<completion::GuestImageDebt> debt) override;
    std::uint64_t              LastSubmitted() const override;
#if REREVVED_DEVELOPER
    bool HostStampsFor(std::uint64_t target, completion::HostStamps& out) const override;
#endif
    // Lock-free; zero unless the config sets timing.
    NativeResolveGraphStats ResolveGraphStats() const noexcept;
    // The ledger's image-write gate, given once the ledger exists. Without
    // it no image is held. Call before draws start.
    void                         SetGuestImageWrites(completion::GuestImageWrites writes);
    GuestReadTemplates&          ReadTemplates() const noexcept;
    void                         BeganSequenced(const NativeDrawSubmission& submission, const GuestReadSnapshot* snapshot) noexcept;
    static constexpr std::size_t kDroppedImages = 16;

private:
    struct State;
    NativeAssembledFrame assemble(const NativeFrameSwap& swap);
    void                 build(const NativeDrawSubmission& submission) noexcept;
    NativeDrawHitMode    hitMode() const noexcept;
    // It reads guest words and may throw, as inside build's try. `lane` is the scene lane's tail: its
    // guest thread has no read snapshot, so the depth words may be read as one range.
    void captureHitTail(NativeDrawHit& hit, const NativeDrawSubmission& submission, bool lane = false);
    void captureHitBegin(NativeDrawHit& hit, bool lane);
    void settleChecked(const NativeDrawSubmission& submission, std::shared_ptr<UiHitCheck> check) noexcept;
    void settle(const NativeDrawSubmission& submission, const GuestWordReader& read, bool captured) noexcept;
    void admitHit(NativeDrawHit& hit);
    void beganSplitHit(NativeDrawHit& hit);
    bool admitJoined(const NativeDrawHit& hit, const NativeDrawHitPrepared& prepared, std::string& detail, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, bool& leaned, std::unique_ptr<NativeDrawReplayRecipe>& rebuilt, bool offTurn = false) const;
    void takePrepared(NativeDrawHit& hit, NativeDrawHitPrepared& prepared);
    void verifyDirect(NativeDrawHit& hit, bool leaned, const NativeDrawHitPrepared* prepared);
    // Sets resolveOwed when it submitted a resolve and another through
    // `sequence` remains.
    // `onlyEpoch`: do nothing unless that many epochs have closed and work through `sequence` is owed.
    std::uint64_t flush(std::uint64_t sequence, std::string& error, bool& retry, bool& resolveOwed, const std::uint64_t* onlyEpoch = nullptr);
    // Caller holds swapMutex. `work` is the span's first operation with host work, or zero. A closing
    // source sets Stopped and returns zero.
    std::uint64_t              submit(NativeCompletionSpan span, std::uint64_t work, std::string& error);
    void                       abandonEpoch(std::uint64_t epoch);
    completion::GuestImageTake takeHeld(std::uint64_t mark);
    std::unique_ptr<State>     state;
};

// 0x826A3568 from its two callers, stride 8.
bool ReadSolidPanelInputs(const NativeDrawSubmission& submission, const ReadMemory& read, SolidDrawInputs& inputs, std::string& error);
bool BuildSolidPanelDraw(const SolidDrawInputs& inputs, const NativeGameplayShaderInterface& shader, NativeDrawReplayRecipe& draw, std::string& detail);

NativeFrameDrawBuilder MakeSolidPanelDrawBuilder(ReadMemory read, std::shared_ptr<const NativeGameplayShaderInterface> shader);
// Rejected-draw diagnostics: hook, caller, UP stride (indexed r1+84, nonindexed r7), shader objects, PS
// word digest, texture fetch 0 (G+0x480). Unreadable fields are named, never guessed; without a reader
// the guest fields are not_read.
std::string     DescribeNativeDrawSubmission(const NativeDrawSubmission& submission, const ReadMemory& read);
bool            ReadNativeDrawShaderWords(const NativeDrawSubmission& submission, const ReadMemory& read, NativeDrawShaderWords& words, std::string& error);
GuestMemoryView MakeResolvedGuestView(std::function<const NativeFrameAssembler*()> assembler, GuestMemoryView raw);

using GuestReadSet = std::vector<std::pair<std::uint32_t, std::uint32_t>>;

struct GuestReadSnapshot
{
    struct Range
    {
        std::uint32_t             address = 0;
        std::vector<std::uint8_t> bytes;
    };

    std::vector<Range> ranges;
    std::uint64_t      shaderEpoch = 0;

    std::span<const std::uint8_t> Find(std::uint64_t address, std::uint64_t size) const noexcept;
    std::uint64_t                 Bytes() const noexcept;
};

// While one is open on this thread, SnapshotReads serves virtual reads from
// its snapshot and notes each in its read set; a read the snapshot does not
// hold is late and reads guest memory. Scopes nest; the innermost applies.
class GuestReadSnapshotScope
{
public:
    GuestReadSnapshotScope(const GuestReadSnapshot* snapshot, GuestReadSet* reads) noexcept;
    ~GuestReadSnapshotScope();
    GuestReadSnapshotScope(const GuestReadSnapshotScope&)            = delete;
    GuestReadSnapshotScope& operator=(const GuestReadSnapshotScope&) = delete;

    static std::optional<std::span<const std::uint8_t>> View(std::uint64_t address, std::uint64_t size) noexcept;
    static std::optional<std::span<const std::uint8_t>> Held(std::uint64_t address, std::uint64_t size) noexcept;
    static std::optional<std::uint64_t>                 CleanEpoch() noexcept;

    std::uint64_t Late() const noexcept
    {
        return late;
    }

private:
    const GuestReadSnapshot* snapshot;
    GuestReadSet*            reads;
    std::uint64_t            late = 0;
    GuestReadSnapshotScope*  outer;
};

ReadMemory SnapshotReads(ReadMemory read);
ReadMemory HeldReads(ReadMemory read);

class GuestReadTemplates
{
public:
    GuestReadTemplates();
    ~GuestReadTemplates();

    void                Learn(const NativeDrawSubmission& submission, const GuestReadSet& reads, std::uint64_t late = 0, const GuestReadSet& dynamic = {});
    void                Exclude(const NativeDrawSubmission& submission);
    static GuestReadSet DynamicReads(const NativeDrawSubmission& submission, const std::function<bool(std::uint32_t, std::uint32_t&)>& read);
    std::uint64_t       LateReads() const noexcept;
    bool                Capture(const NativeDrawSubmission& submission, const GuestMemoryView& view, GuestReadSnapshot& snapshot) const;

    static constexpr std::size_t   kMaxRanges  = 64;
    static constexpr std::uint64_t kMaxBytes   = 64 * 1024;
    static constexpr std::size_t   kMaxEntries = 8192;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace rerevved::gpu::guest_d3d
