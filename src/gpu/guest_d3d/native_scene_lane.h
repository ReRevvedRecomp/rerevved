#pragma once

#include "gpu/completion/completion_ledger.h"

#include "draw_run_tally.h"
#include "native_draw_hook.h"
#include "scene_draw_adapter.h"
#include "scene_input_epoch.h"
#include "scene_lane_memo.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

struct PPCContext;

namespace rerevved::gpu::guest_d3d
{

enum class NativeDrawReason : std::uint8_t;
struct NativeDrawHit;
struct NativeDrawHitLedger;

class NativeFrameAssembler;
struct NativeDrawSubmission;

// The hook offers a scene repeat draw to the lane before beginning a root. On
// refusal the hook starts the root again through normal dispatch.

enum class SceneLaneReason : std::uint8_t
{
    Busy,
    Off,
    Diagnostics,
    NoViews,
    Draft,
    Target,
    EndedSet,
    NoBucket,
    NoEntry,
    Stale,
    Stamp,
    Record,
    Facts,
    Slots,
    Verify,
    Changed,
    Failed,
    RenewEpoch,
    RenewLeader,
    RenewChanged,
    RenewVerify,
    Count,
};
inline constexpr std::size_t kSceneLaneReasonCount = static_cast<std::size_t>(SceneLaneReason::Count);

inline constexpr std::array<std::string_view, kSceneLaneReasonCount> kSceneLaneReasonNames{
    "busy",
    "off",
    "diagnostics",
    "no_views",
    "draft",
    "target",
    "ended_set",
    "no_bucket",
    "no_entry",
    "stale",
    "stamp",
    "record",
    "facts",
    "slots",
    "verify",
    "changed",
    "failed",
    "renew_epoch",
    "renew_leader",
    "renew_changed",
    "renew_verify",
};

// The owner publishes these only while the dispatcher, assembler, ledger and scene
// family they name stay installed, and withdraws them before the dispatcher's removal.
// Threads reach them only through the dispatcher's in-flight reference.
struct SceneLaneParts
{
    NativeFrameAssembler*         assembler = nullptr;
    completion::CompletionLedger* ledger    = nullptr;
    SceneCorpusFamily             scene;
    std::size_t                   sceneIndex = 0;
    bool                          epoch      = false;
    bool                          renew      = false;
};

void PublishSceneLane(NativeDrawDispatcher& dispatcher, const SceneLaneParts* parts) noexcept;

// It only skips the attempt; the parts are reached through the dispatcher's
// in-flight reference alone.
extern std::atomic<bool> sceneLaneEnabled;

inline bool SceneLaneEnabled() noexcept
{
    return sceneLaneEnabled.load(std::memory_order_relaxed);
}

// True when the lane began the root: it is open, `token` names it, and the hook
// adopts it (NativeDrawScope::Adopt). False: the hook begins the root itself.
bool TryNativeSceneLane(const PPCContext& ctx, const std::uint8_t* base, bool diagnostics, NativeDrawToken& token) noexcept;
void NoteNativeSceneLaneConsume(bool consumed) noexcept;
void NoteSceneLanePrefetch(SuccessorOutcome outcome) noexcept;

void BeginDrawLedger(completion::CompletionLedger& ledger, NativeDrawHook hook, std::uint32_t caller);
void BeginLaneDrawLedger(completion::CompletionLedger& ledger, NativeDrawHook hook, std::uint32_t caller);

// The last argument is false for a UI hit (native_ui_hit_split), whose draw has
// returned: the step may not read guest memory for it.
using NativeHitRecord = std::function<void(const NativeDrawSubmission&, std::optional<NativeDrawReason>, const std::optional<completion::CompletionLedger::DetachedDraw>&, bool)>;

void RecordNativeDrawHit(const NativeDrawSubmission& submission, NativeDrawHit& hit, std::optional<NativeDrawReason> verdict, const NativeHitRecord& record);

// Set at startup.
void SetSceneLaneDrawRuns(bool on) noexcept;

// Set at startup.
void SetSceneLaneRunStats(bool on) noexcept;

struct SceneLaneCounts
{
    bool                                                runStatsOn = false;
    std::uint64_t                                       runs = 0, runDraws = 0;
    std::array<std::uint64_t, kDrawRunBucketCount>      runBuckets{};
    std::array<std::uint64_t, kDrawRunBreakCount>       runBreaks{};
    std::uint64_t                                       tried = 0, taken = 0, consumed = 0, refused = 0;
    std::uint64_t                                       tailDropped = 0;
    std::array<std::uint64_t, kSceneLaneReasonCount>    notTaken{};
    std::uint64_t                                       samples = 0, totalNanoseconds = 0;
    std::array<std::uint64_t, kSceneLaneStageCount>     stageNanoseconds{};
    std::array<std::uint64_t, kSceneLaneMemoCount>      memoApplied{}, memoDeclined{};
    std::uint64_t                                       targetFast = 0, targetSlow = 0;
    bool                                                renewOn         = false;
    std::uint64_t                                       renewServed     = 0;
    bool                                                prefetchOn      = false;
    std::uint64_t                                       prefetchPredHit = 0, prefetchPredMiss = 0;
    std::uint64_t                                       epochFast = 0;
    std::array<std::uint64_t, kSceneLaneEpochFateCount> epochSlow{};
    std::array<std::uint64_t, kSceneLaneEpochFateCount> epochSlowNewFrame{};
    std::array<std::uint64_t, kSceneLaneMovedByCount>   epochMovedBy{};
    std::array<std::uint64_t, kSceneInputSourceCount>   epochBumps{};
};

inline constexpr std::uint32_t kSceneLaneSampleEvery = 64;

SceneLaneCounts SnapshotSceneLaneCounts() noexcept;
// Process-wide input bumps survive the reset.
void        ResetSceneLaneCounts() noexcept;
std::string FormatSceneLaneCounts(const SceneLaneCounts& counts);

} // namespace rerevved::gpu::guest_d3d
