#pragma once

#include "gpu/d3d12/native_draw_replay.h"
#include "guest_render_capture.h"
#include "hit_constant_delta.h"
#include "native_draw_dispatch.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

struct SceneShadowRange
{
    std::uint32_t begin = 0, end = 0;
};

// The shadow words a hit refreshes instead of keying: the float shader constants and user clip plane 0, which
// a recipe holds by value when its draw clips by a plane and otherwise never reads.
inline constexpr SceneShadowRange kSceneFloatConstantWords{ 0x780, 0x2580 };
inline constexpr SceneShadowRange kSceneClipPlaneWords{ 0x2820, 0x2830 };

// Whichever thread first admits a hit of the plan the long way publishes these parts, once and lock-free; they
// are read by every thread that admits a hit of it and freed with the plan, never earlier. A copy of a plan
// starts without them.
class HitPrepared
{
public:
    HitPrepared() = default;

    HitPrepared(const HitPrepared&) noexcept
    {
    }

    HitPrepared& operator=(const HitPrepared&) = delete;
    ~HitPrepared();

    const NativeDrawReplayPrepared* Get() const noexcept
    {
        return held_.load(std::memory_order_acquire);
    }

    const NativeDrawReplayPrepared* Publish(std::unique_ptr<const NativeDrawReplayPrepared> made) const noexcept;

private:
    mutable std::atomic<const NativeDrawReplayPrepared*> held_{ nullptr };
};

struct HitPlan
{
    std::shared_ptr<const NativeDrawReplayRecipe>        native;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> resolved;
    std::string                                          detail;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> vertexRegisters, pixelRegisters;
    HitPrepared                                          prepared;
};

inline constexpr std::size_t kHitConstantBytes = kSceneFloatConstantWords.end - kSceneFloatConstantWords.begin;
inline constexpr std::size_t kHitClipBytes     = kSceneClipPlaneWords.end - kSceneClipPlaneWords.begin;
static_assert(kHitConstantBytes == kHitDeltaImageBytes);
inline constexpr std::size_t kHitTextureLimit = 32;

inline constexpr std::array<std::uint32_t, 13> kHitGuestWordOffsets{ 0x4BC, 0x28C0, 0x28C4, 0x28C8, 0x28DC, 0x2934, 0x2938, 0x293C, 0x2954, 0x2A48, 0x2A4C, 0x2ABC, 0x30A8 };

inline constexpr std::array<std::uint32_t, 3> kHitDepthWords{ 0x1C, 0x24, 0x18 };

constexpr std::size_t HitGuestWordIndex(std::uint32_t offset) noexcept
{
    for (std::size_t i = 0; i < kHitGuestWordOffsets.size(); ++i)
        if (kHitGuestWordOffsets[i] == offset)
            return i;
    return kHitGuestWordOffsets.size();
}

// With a nonzero `seq` the constants belong to a chain (HitDeltaProducer): a delta holds only the groups
// `masks` name, packed at the front, and a verify sample holds the full bytes and the masks its delta would
// have used. Otherwise they are full.
struct HitBlock
{
    std::shared_ptr<const HitPlan>                         plan;
    std::array<std::uint8_t, kHitConstantBytes>            constants;
    HitConstantKind                                        kind = HitConstantKind::Full;
    HitDeltaMasks                                          masks;
    std::uint64_t                                          seq = 0;
    std::array<std::uint8_t, kHitClipBytes>                clip{};
    std::array<std::uint64_t, kHitTextureLimit>            frameIds{};
    std::array<std::uint32_t, kHitGuestWordOffsets.size()> guestWords{};
};

// The worker prefetches the memory the admission of the hits queued behind the one it runs will read. A queued
// hit is owned by its job until the job runs, and its plan, the plan's recipe and the plan's published parts
// are immutable and kept alive by the hit's block, so the stages below read them without a lock.
enum class HitPrefetchStage : std::uint8_t
{
    Block,   // the block's lines (it holds the plan pointer)
    Plan,    // the plan's header
    Objects, // the plan's vectors, the recipe object and the prepared parts object
    Members, // the recipe's samplers, shared constants and payload headers, and the parts' bindings
    Count,
};

inline constexpr std::size_t kHitPrefetchAhead      = 2;
inline constexpr std::size_t kHitPrefetchBlockLines = 130, kHitPrefetchPlanLines = 3, kHitPrefetchObjectLines = 70, kHitPrefetchMemberLines = 40;

constexpr std::size_t HitPrefetchPlaces(HitPrefetchStage stage, std::size_t ahead = kHitPrefetchAhead) noexcept
{
    return (std::size_t(HitPrefetchStage::Count) - std::size_t(stage)) * ahead;
}

bool PrefetchQueuedHit(const HitBlock& block, HitPrefetchStage stage) noexcept;

template <typename HitAt>
std::size_t PrefetchHitsPrime(std::size_t count, HitAt&& hitAt, std::size_t ahead = kHitPrefetchAhead) noexcept
{
    std::size_t started = 0;
    for (std::size_t s = 0; s < std::size_t(HitPrefetchStage::Count); ++s)
    {
        const auto stage = HitPrefetchStage(s);
        for (std::size_t j = 1; j < HitPrefetchPlaces(stage, ahead) && j < count; ++j)
            if (const HitBlock* block = hitAt(j))
                started += PrefetchQueuedHit(*block, stage) && stage == HitPrefetchStage::Block;
    }
    return started;
}

template <typename HitAt>
std::size_t PrefetchHitsAhead(std::size_t running, std::size_t count, HitAt&& hitAt, std::size_t ahead = kHitPrefetchAhead) noexcept
{
    std::size_t started = 0;
    for (std::size_t s = 0; s < std::size_t(HitPrefetchStage::Count); ++s)
    {
        const auto stage = HitPrefetchStage(s);
        const auto j     = running + HitPrefetchPlaces(stage, ahead);
        if (j < count)
            if (const HitBlock* block = hitAt(j))
                started += PrefetchQueuedHit(*block, stage) && stage == HitPrefetchStage::Block;
    }
    return started;
}

struct NativeDrawHitBegin
{
    std::optional<NativeRenderFramePass::Target> decoded;
    std::optional<GuestTiling>                   tiling;
    GuestTarget                                  target;
    bool                                         mapped = false, depthView = false;
    std::uint64_t                                needs         = 0;
    bool                                         depthCaptured = false;
    std::uint32_t                                depthSurface  = 0;
    std::array<std::optional<std::uint32_t>, 3>  depthWords;
};

struct NativeDrawHitLedger
{
    std::uint64_t span  = 0;
    std::size_t   index = 0;
    bool          open  = false;
};

// The chain follows the thread and device that last entered a root or staged a hit. A change of either turns
// deltas off, with every hit a full copy outside the chain, until a frame closes that saw no change; the frame
// after a hand-over is therefore still off.
class HitDeltaProducer
{
public:
    void Enable(std::uint32_t verifyEvery) noexcept;

    bool Enabled() const noexcept
    {
        return enabled;
    }

    void NoteRoot(std::thread::id thread, std::uint32_t graphics, const HitDeltaMasks* read) noexcept;
    void Break() noexcept;
    void CloseFrame() noexcept;

    struct Stage
    {
        HitConstantKind kind = HitConstantKind::Full;
        HitDeltaMasks   masks;
        std::uint64_t   seq = 0;
    };

    // A root begun before the last Break stages a keyframe that does not restart the chain.
    Stage Next(std::thread::id thread, std::uint32_t graphics, HitDeltaMasks captured = {}) noexcept;

private:
    bool followLocked(std::thread::id thread, std::uint32_t graphics, bool deviceKnown) noexcept;
    void breakLocked() noexcept;

    bool            enabled        = false;
    std::uint32_t   verifyInterval = 0;
    std::uint64_t   epoch          = 0;
    std::mutex      mutex;
    bool            valid = false, followed = false, deviceSet = false, off = false, mixed = false;
    std::thread::id owner;
    std::uint32_t   device = 0;
    HitDeltaMasks   pending;
    std::uint64_t   seq = 0, eligible = 0;
};

struct HitDeltaState
{
    HitDeltaProducer producer;
    HitConstantChain chain;
};

// The join runs once per posted hit, in post order, and takes the chain's image at the hit's seq; the prepare
// runs once, after it, and leaves what the finish's admission would leave in the draft. The dispatcher's
// hand-offs order every write here before its reader.
struct NativeDrawHitResult
{
    bool done = false, admitted = false, leaned = false, helped = false;
    // Prepared before its turn by the draw worker itself, running ahead of a hit another thread holds. `helped`
    // and `early` both mark an answer made off its turn: a failure then is never final.
    bool                                             early = false;
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
    std::shared_ptr<const NativeDrawReplayRecipe>    refused;
    std::unique_ptr<NativeDrawReplayRecipe>          rebuilt;
    std::string                                      detail;
    std::exception_ptr                               failure;

    void Reset() noexcept
    {
        done = admitted = leaned = helped = early = false;
        failure                                   = nullptr;
        admission.reset();
        refused.reset();
        rebuilt.reset();
        detail.clear();
    }
};

struct NativeDrawHitPrepared
{
    bool joined = false, imaged = false;
    // The draw worker gave up joining this hit at its own turn: its finish joins it, and no join passes it first.
    // Written under the dispatcher's join lock.
    bool                                          givenUp       = false;
    bool                                          sequenceError = false;
    std::array<std::uint8_t, kHitDeltaImageBytes> image{};
    std::exception_ptr                            joinFailure;
    NativeDrawHitResult                           result;
    NativeDrawHitResult                           helper;
    bool                                          fromHelper = false;
    NativeDrawHitPrepared*                        next       = nullptr;

    NativeDrawHitResult& Answer() noexcept
    {
        return fromHelper ? helper : result;
    }

    void Reset() noexcept
    {
        joined = imaged = fromHelper = givenUp = sequenceError = false;
        joinFailure                                            = nullptr;
        result.Reset();
        helper.Reset();
    }
};

// The dispatcher sets it before the job and clears it after, so a hit has no field for it.
inline thread_local NativeDrawHitPrepared* nativeDrawHitPrepared = nullptr;

inline NativeDrawHitPrepared* CurrentNativeDrawHitPrepared() noexcept
{
    return nativeDrawHitPrepared;
}

// The guest thread fills block and begin in began; the dispatcher adds the root's end. Objects are pooled.
struct NativeDrawHit
{
    NativeDrawSubmission                            submission;
    std::array<std::uint32_t, kNativeDrawHookCount> calls{};
    int                                             end       = 0;
    std::uint32_t                                   helpIndex = 0;
    HitBlock                                        block;
    HitDeltaState*                                  delta = nullptr;
    NativeDrawHitBegin                              begin;
    NativeDrawHitLedger                             ledger;
    // Only the finish writes it: a prepare callback gets the hit const.
    std::optional<std::uint32_t> missed;

    bool ReadGuestWord(std::uint32_t g, std::uint32_t address, std::uint32_t& word) noexcept;
};

// The hit keeps the size and field offsets it has without any option: helpIndex sits in the padding after `end`.
static_assert(offsetof(NativeDrawHit, helpIndex) == offsetof(NativeDrawHit, end) + sizeof(int));
static_assert(offsetof(NativeDrawHit, block) == offsetof(NativeDrawHit, end) + 2 * sizeof(int));
static_assert(sizeof(void*) != 8 || (sizeof(NativeDrawHit) == 8776 && offsetof(NativeDrawHit, block) == 240 && offsetof(NativeDrawHit, delta) == 8296 && offsetof(NativeDrawHit, missed) == 8768));

enum class NativeDrawHitMode : std::uint8_t
{
    Off,         // the hit is built inline, as without the option
    On,          // the hit is captured for the worker
    Alias,       // the assembler has no surface registry: inline, counted
    Unsupported, // the assembler cannot decide a captured hit: inline, counted
};

struct NativeDrawHitSlot
{
    NativeDrawHit*    hit  = nullptr;
    bool              set  = false;
    NativeDrawHitMode mode = NativeDrawHitMode::Off;
};

inline thread_local NativeDrawHitSlot nativeDrawHitSlot;

inline NativeDrawHitMode CurrentNativeDrawHitMode() noexcept
{
    return nativeDrawHitSlot.mode;
}

NativeDrawHit& StageNativeDrawHit();

inline void DrainNativeDrawHits() noexcept
{
    if (nativeDrawHitSlot.mode == NativeDrawHitMode::On)
        DrainNativeDraws(NativeDrawDrainSite::DrawHitInline);
}

inline void PublishNativeDrawHit() noexcept
{
    nativeDrawHitSlot.set = true;
}

inline NativeDrawHit* PendingNativeDrawHit() noexcept
{
    return nativeDrawHitSlot.set ? nativeDrawHitSlot.hit : nullptr;
}

std::unique_ptr<NativeDrawHit> TakeNativeDrawHit() noexcept;
void                           DiscardNativeDrawHit() noexcept;
void                           NoteNativeDrawHitDropped(const NativeDrawHit& hit) noexcept;
std::unique_ptr<NativeDrawHit> AcquireNativeDrawHit();
void                           ReleaseNativeDrawHit(std::unique_ptr<NativeDrawHit> hit) noexcept;

enum class NativeDrawSplitDecline : std::uint8_t
{
    Alias,         // no surface registry
    Verify,        // the fast table's verify interval builds this hit fresh
    Unexpressible, // the capture could not hold what the decisions take
    NoSequencer,   // the dispatcher has no worker
    QueueFull,
    PostFailed,
    Shutdown,
    Count,
};

const char* NativeDrawSplitDeclineName(NativeDrawSplitDecline reason) noexcept;

struct NativeDrawSplitCounters
{
    std::uint64_t                                                         posted = 0;
    std::array<std::uint64_t, std::size_t(NativeDrawSplitDecline::Count)> inlined{};
};

void                    CountNativeDrawSplitPosted() noexcept;
void                    CountNativeDrawSplitInline(NativeDrawSplitDecline reason) noexcept;
NativeDrawSplitCounters NativeDrawSplitSnapshot() noexcept;

enum class NativeDrawHitChainCount : std::uint8_t
{
    Keyframe,
    Delta,
    DeltaGroup,
    Verified,
    Mismatch,
    Break,
    SeqError,
    Count,
};

void                                                                   CountNativeDrawHitChain(NativeDrawHitChainCount which, std::uint64_t amount = 1) noexcept;
std::array<std::uint64_t, std::size_t(NativeDrawHitChainCount::Count)> NativeDrawHitChainSnapshot() noexcept;
enum class NativeDrawHitDirectCount : std::uint8_t
{
    Admit,
    Verified,
    Mismatch,
    Count,
};

void                                                                    CountNativeDrawHitDirect(NativeDrawHitDirectCount which) noexcept;
std::array<std::uint64_t, std::size_t(NativeDrawHitDirectCount::Count)> NativeDrawHitDirectSnapshot() noexcept;
void                                                                    ReportNativeDrawHitDirect() noexcept;

enum class NativeDrawHitLeanCount : std::uint8_t
{
    Hit,      // hits admitted from their plan's prepared parts
    Prepared, // plans that published usable parts
    Dropped,  // plans freed holding usable parts
    Count,
};

void                                                                  CountNativeDrawHitLean(NativeDrawHitLeanCount which) noexcept;
std::array<std::uint64_t, std::size_t(NativeDrawHitLeanCount::Count)> NativeDrawHitLeanSnapshot() noexcept;
void                                                                  ReportNativeDrawHitLean() noexcept;

enum class NativeDrawPrepareAuditCount : std::uint8_t
{
    Audited,
    Mismatch,
    Count,
};

void                                                                       CountNativeDrawPrepareAudit(NativeDrawPrepareAuditCount which) noexcept;
std::array<std::uint64_t, std::size_t(NativeDrawPrepareAuditCount::Count)> NativeDrawPrepareAuditSnapshot() noexcept;
void                                                                       ReportNativeDrawPrepareAudit() noexcept;
std::string                                                                FormatNativeDrawSplit(const NativeDrawSequencerStats& sequencer);
std::string                                                                FormatNativeDrawDrainStats(const NativeDrawDrainStats& stats);

} // namespace rerevved::gpu::guest_d3d
