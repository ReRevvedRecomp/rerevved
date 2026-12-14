#pragma once

#include "indexed_buffer_draw_inputs.h"
#include "leader_draw_adapter.h"
#include "native_draw_families.h"
#include "native_draw_hit.h"
#include "scene_input_epoch.h"
#include "scene_lane_prefetch.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

struct SceneDrawShader
{
    NativeGameplayShaderInterface shader;
    std::uint32_t                 stride = 0;
    std::vector<std::uint32_t>    attributeOffsets;
    std::uint32_t                 pixelTextures = 0;
    bool                          vertexTexture = false;
};

struct SceneDrawCatalog
{
    std::vector<SceneDrawShader> entries;
    std::vector<SceneDrawShader> depthOnly;

    std::vector<const SceneDrawShader*> WithPixel(std::string_view pixelWordDigest) const;
};

struct SceneTargetForm
{
    std::uint32_t surfaceInfo = 0, colorInfo = 0, depthInfo = 0, scissor = 0;
    std::uint32_t width = 0, height = 0, sampleCount = 0;
};

// Fog pass: 0x8230686C draws a single-sample 1280x720 k_16_16 surface at EDRAM base 0 or 0x2D0.
// Post pass: 0x8250C768 draws 2X k_2_10_10_10 at 1280x720 and 640x368.
// A 2X off-screen surface's pitch equals its width.
inline constexpr std::array<SceneTargetForm, 11> kSceneTargetForms{ {
    { 0x0A010280, 0, 0x530, 0x02D00500, 1280, 720, 4 },
    { 0x0A010280, 0, 0x530, 0x015F0500, 1280, 720, 4 },
    { 0x08000230, 0, 0x720, 0x02000200, 512, 512, 1 },
    { 0x10000410, 0, 0x4C0, 0x04000400, 1024, 1024, 1 },
    { 0x14000500, 0, 0x530, 0x02D00500, 1280, 720, 1 },
    { 0x0A010280, 0, 0x690, 0x01680280, 640, 368, 4 },
    { 0x05010140, 0, 0x7A0, 0x00B40140, 320, 192, 4 },
    { 0x14000500, 0x00040000, 0x530, 0x02D00500, 1280, 720, 1 },
    { 0x14000500, 0x000402D0, 0x530, 0x02D00500, 1280, 720, 1 },
    { 0x0A010280, 0x00020000, 0x530, 0x02D00500, 1280, 720, 4 },
    { 0x0A010280, 0x00020000, 0x690, 0x01680280, 640, 368, 4 },
} };

// RB_COLOR_INFO format (bits 16..19): 0 k_8_8_8_8, 2 k_2_10_10_10, 4 k_16_16.
constexpr std::uint32_t SceneTargetColorFormat(const SceneTargetForm& form)
{
    return (form.colorInfo >> 16) & 0xF;
}

inline constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 16> kSceneFixedState{ {
    { 0x200E, 0 },
    { 0x200F, 0x20002000 },
    { 0x2080, 0 },
    { 0x2081, 0 },
    { 0x2100, 0xFFFFFF },
    { 0x2101, 0 },
    { 0x2102, 0 },
    { 0x2104, 15 },
    { 0x2113, 0x3F800000 },
    { 0x2114, 0 },
    { 0x2204, 0x80000 },
    { 0x2206, 0x43F },
    { 0x2208, 4 },
    { 0x2302, 4 },
    { 0x2307, 0xFF000 },
    { 0x2308, 0xFF100 },
} };

inline constexpr std::array<std::uint32_t, 6> kSceneDepthControls{ 0x24F00736, 0x24F00732, 0x24F00730, 0x24F00770, 0x24F00772, 0x24F00776 };
// Fog also uses ONE/ONE reverse-subtract and minimum; the particles of 0x82510BFC
// also use ONE/ONE color with ONE/ZERO alpha.
inline constexpr std::array<std::uint32_t, 9> kSceneBlendControls{ 0x00010706, 0x00010001, 0x00010106, 0x07060706, 0x01010101, 0x01060106, 0x01810181, 0x01410141, 0x00010101 };
// RB_COLOR_MASK on a k_16_16 form may also write red or green alone: the fog
// passes of 0x8230686C accumulate into one channel at a time.
inline constexpr std::array<std::uint32_t, 2> kScenePackedColorMasks{ 1, 2 };
inline constexpr std::array<std::uint32_t, 3> kSceneRasterControls{ 0x18002, 0x18000, 0x18006 };
inline constexpr std::uint32_t                kSceneUserClipControl = 0x80001;
// A depth-only draw shares the fixed state but RB_COLOR_MASK 0 and
// RB_MODECONTROL 5 (depth only), as its commit leaves them: { 0x2104, 0x2208 }.
inline constexpr std::array<std::uint32_t, 2> kSceneDepthOnlyState{ 0, 5 };
// RB_COLOR_MASK of a draw that runs its pixel shader in RB_MODECONTROL 4 but
// writes no color: the host draw keeps depth, stencil and kill.
inline constexpr std::uint32_t kSceneNoColorMask = 0;

inline constexpr std::array<std::uint32_t, 10> kSceneTextureFormats{ 2, 6, 18, 19, 20, 22, 31, 32, 36, 54 };

struct SceneDrawRecipe
{
    NativeDrawReplayRecipe               native;
    std::vector<std::uint8_t>            patchedVertexCode, effectiveState;
    std::vector<NativeDrawReplayTexture> textures;
    std::vector<NativeDrawReplaySampler> samplers;
    const SceneDrawShader*               entry = nullptr;
    const SceneTargetForm*               form  = nullptr;
    std::vector<const SceneDrawShader*>  pair;
};

struct SceneBuildCacheState;

// Throws when the plan does not fit them.
HitBlock CaptureHit(std::shared_ptr<const HitPlan> plan, std::span<const std::uint8_t> shadow, std::span<const std::optional<NativeResolvedTexture>> resolved);
// The block's sequence number is zero for an unchained full image.
void CaptureHit(std::shared_ptr<const HitPlan> plan, std::span<const std::uint8_t> shadow, std::span<const std::optional<NativeResolvedTexture>> resolved, HitBlock& block, HitDeltaProducer* producer = nullptr, std::uint32_t graphics = 0);
// Throws when the block does not follow the chain's last hit.
void FinishHit(const HitBlock& block, NativeDrawReplayRecipe& recipe, std::string& detail, HitDeltaState* delta = nullptr);
// For a block FinishHit or AdmitHit already finished, while its chain still holds that hit.
void RebuildHit(const HitBlock& block, NativeDrawReplayRecipe& recipe, std::string& detail, HitDeltaState* delta = nullptr);
// A failure after the patch, in the admission, returns false with neither set and the chain
// joined; the caller rebuilds the recipe with RebuildHit.
bool AdmitHit(const HitBlock& block, std::string& detail, HitDeltaState* delta, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error);
bool AdmitHitLean(const HitBlock& block, std::string& detail, HitDeltaState* delta, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error, bool& leaned);

// Takes no lock but the chain's, so the finish that meets it breaks the chain (the producer's lock).
struct HitSequenceError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

// native_draw_drain_help: copies the chain's image at the block's seq into `image` under the same hold of
// the chain. A sequence error is reported in `sequenceError`, never thrown, for a caller that holds a lock
// (the dispatcher's join lock).
bool JoinHit(const HitBlock& block, HitDeltaState* delta, HitConstantImage image, bool& sequenceError);
// `joined` is the image JoinHit copied (null for an unchained block); these run on any thread in any order.
// `offTurn`: a failure after the patch propagates instead of becoming a rebuilt answer, so the finish
// admits the hit itself.
bool AdmitJoinedHit(const HitBlock& block, const std::uint8_t* joined, std::string& detail, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error, bool offTurn = false);
bool AdmitJoinedHitLean(const HitBlock& block, const std::uint8_t* joined, std::string& detail, std::shared_ptr<const NativeDrawReplayAdmission>& admission, std::shared_ptr<const NativeDrawReplayRecipe>& refused, std::string& error, bool& leaned, bool offTurn = false);
void SetNativeHitAdmitFailForTest(int count) noexcept;
void RebuildJoinedHit(const HitBlock& block, const std::uint8_t* joined, NativeDrawReplayRecipe& recipe, std::string& detail);

struct SceneDrawMemoCounters
{
    std::uint64_t hits = 0, misses = 0, stores = 0, evictions = 0;
    std::uint64_t disqualified   = 0;
    std::uint64_t firstSightings = 0;
    std::uint64_t verified = 0, mismatches = 0;
    std::uint64_t missFirst = 0, missSecond = 0, missEvictedIdle = 0, missEvictedClear = 0, missUnserved = 0, missRefused = 0;
    std::uint64_t clearedTemplates    = 0;
    std::uint64_t missEvictedIdleAge8 = 0, missEvictedIdleAge32 = 0, missEvictedIdleAge64 = 0, missEvictedIdleAge128 = 0, missEvictedIdleAgeMore = 0;
    std::uint64_t templates = 0, memoBytes = 0, fastEntries = 0, particlePlans = 0;
};

// A later reading below the earlier one (a newer family's counters) counts from zero,
// as does any single counter below its earlier value.
std::string FormatDrawMemoSightings(const SceneDrawMemoCounters& after, const SceneDrawMemoCounters& earlier);

inline constexpr std::size_t kSceneFastBucketLimit = 8;

struct SceneDrawFastAudit
{
    enum class Fate : std::uint8_t
    {
        Unset,
        ClaimedEarlier,
        ReaderDeclined,
        ReaderRefused,
        IdentityRefused,
        DepthOnly,
        PixelCode,
        MemoOff,
        Unkeyable,
        FirstSighting,
        NotStored,
        BuildRefused,
        NoHeader,
        Unmirrored,
        TextureSlots,
        PixelStageList,
        NoCoveringScope,
        FrameTextureId,
        ShaderJournal,
        DeferredUnsound,
        Threw,
        Filed,
        Count,
    };
    enum class Why : std::uint8_t
    {
        Present,
        Swept,
        Cleared,
        MetNotFiled,
        NewCaller,
        NewState,
        NewArgs,
        NewPair,
        NewIndex,
        NewStream,
        NewHeader,
        NewAmbiguous,
        NewMany,
        Count,
    };

    static constexpr std::size_t kCauses = 3, kClaimers = 8, kSizeClasses = 12;

    std::array<std::array<std::uint64_t, kCauses>, std::size_t(Fate::Count)>     fates{};
    std::array<std::array<std::uint64_t, kCauses>, std::size_t(Why::Count)>      filed{};
    std::array<std::uint64_t, kClaimers>                                         claimedBy{};
    std::array<std::array<std::uint64_t, kSizeClasses>, kGuestResourceKindCount> unmirrored{};

    void        Subtract(const SceneDrawFastAudit& before);
    void        Add(const SceneDrawFastAudit& other);
    std::string Format() const;
};

enum class RebindFault : std::uint8_t
{
    NoneNever,
    NoneUnrecorded,
    NoneReplaced,
    NoneKeyLimit,
    NoneLimit,
    NoneBound,
    NoneDisabled,
    ContentNewStream,
    ContentNewIndex,
    ContentIndexBytes,
    ContentStreamBytes,
    ContentStreamShort,
    CheckPack,
    CheckRounding,
    CheckScalar,
    CheckHeader,
    CheckWord,
    CheckFetch,
    CheckStamp,
    CheckHolds,
    Count
};
inline constexpr std::size_t                                kRebindFaultCount = std::size_t(RebindFault::Count);
inline constexpr std::array<const char*, kRebindFaultCount> kRebindFaultNames{ "none_never", "none_unrecorded", "none_replaced", "none_key_limit", "none_limit", "none_bound", "none_disabled", "content_new_stream", "content_new_index", "content_index_bytes", "content_stream_bytes", "content_stream_short", "check_pack", "check_rounding", "check_scalar", "check_header", "check_word", "check_fetch", "check_stamp", "check_holds" };

enum class RebindKeyField : std::uint8_t
{
    Caller,
    R3,
    R4,
    R5,
    R6,
    R7,
    HeaderFlags,
    HeaderSize,
    VertexObject,
    PixelObject,
    Cache,
    Count
};
inline constexpr std::size_t                                   kRebindKeyFieldCount = std::size_t(RebindKeyField::Count);
inline constexpr std::array<const char*, kRebindKeyFieldCount> kRebindKeyFieldNames{ "caller", "r3", "r4", "r5", "r6", "r7", "hdr_flags", "hdr_size", "vs_obj", "ps_obj", "cache" };

struct LeaderFastCounters
{
    std::uint64_t                                   lookups = 0, hits = 0, sceneHits = 0, noEntry = 0, keyBytes = 0, stamp = 0, otherMisses = 0;
    std::uint64_t                                   filed = 0, unmirrored = 0, noScope = 0, notFiled = 0, entries = 0;
    std::uint64_t                                   verified = 0, mismatches = 0;
    std::uint64_t                                   evicted = 0;
    std::uint64_t                                   rebound = 0, rebindFiled = 0, rebindNoCandidate = 0, rebindDeclaration = 0, rebindSize = 0, rebindWords = 0, rebindContent = 0;
    std::uint64_t                                   rebindUnmirrored = 0, rebindFailed = 0, rebindRaced = 0;
    std::uint64_t                                   rebindHashed = 0, rebindCompared = 0;
    std::uint64_t                                   rebindKept = 0, rebindAttempts = 0, rebindNanoseconds = 0;
    std::array<std::uint64_t, kRebindFaultCount>    rebindFaults{};
    std::uint64_t                                   rebindNearestLookups = 0;
    std::array<std::uint64_t, kRebindKeyFieldCount> rebindNearest{};
};

std::string FormatRebindFaults(const LeaderFastCounters& now, const LeaderFastCounters& was);

struct SceneParticlePlanCounters
{
    std::uint64_t            lookups = 0, hits = 0, misses = 0, busy = 0, memoHits = 0, refreshFailed = 0, firstSightings = 0, compared = 0, mismatches = 0, inputsMoved = 0, fallbacks = 0;
    std::vector<std::string> causes;
};

struct SceneDrawFastCounters
{
    std::uint64_t                lookups = 0, hits = 0;
    std::uint64_t                deferredLookups = 0, deferredHits = 0;
    std::uint64_t                noEntry = 0, keyBytes = 0, stamp = 0, shaderEpoch = 0, slotPattern = 0, facts = 0, ineligible = 0;
    std::uint64_t                frameChange = 0, framesSeen = 0, hookAdvances = 0;
    std::array<std::uint64_t, 5> hookAdvanceCauses{};
    std::uint64_t                hookSkips   = 0;
    std::uint64_t                revalidated = 0;
    std::uint64_t                verified = 0, mismatches = 0;
    std::uint64_t                entries = 0;
    std::vector<std::string>     causes;
    std::uint64_t                bucketOverflows = 0;
    std::string                  keyWords;
    SceneDrawFastAudit           audit;
    LeaderFastCounters           leader;
};

struct SceneDrawFastStages
{
    std::uint64_t hits = 0, key = 0, checks = 0, slots = 0, serve = 0, finish = 0, views = 0, copy = 0;
};

enum class SceneLaneStage : std::uint8_t
{
    Views,
    KeyMatch,
    Checks,
    Queries,
    Target,
    Capture,
    Tail,
    Ledger,
    Count,
};
inline constexpr std::size_t kSceneLaneStageCount = static_cast<std::size_t>(SceneLaneStage::Count);

class SceneLaneClock
{
public:
    SceneLaneClock() = default;

    explicit SceneLaneClock(std::array<std::uint64_t, kSceneLaneStageCount>* sums) noexcept
    : sums(sums)
    {
        if (sums)
            last = std::chrono::steady_clock::now();
    }

    void Mark(SceneLaneStage stage) noexcept
    {
        if (!sums)
            return;
        const auto now = std::chrono::steady_clock::now();
        (*sums)[static_cast<std::size_t>(stage)] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count());
        last = now;
    }

private:
    std::array<std::uint64_t, kSceneLaneStageCount>* sums = nullptr;
    std::chrono::steady_clock::time_point            last;
};

enum class SceneLaneServe : std::uint8_t
{
    Hit,
    Rejected,
    Off,
    NoBucket,
    NoEntry,
    Stale,
    Stamp,
    Record,
    Facts,
    Slots,
    Verify,
    Changed,
    NoViews,
    Failed,
    RenewEpoch,
    RenewLeader,
    RenewChanged,
    RenewVerify,
    Count,
};
inline constexpr std::size_t kSceneLaneServeCount = static_cast<std::size_t>(SceneLaneServe::Count);

enum class SceneLaneEpochFate : std::uint8_t
{
    Off,
    Fast,
    First,
    Moved,
    Excluded,
    Verify,
    Fetch,
    Count,
};
inline constexpr std::size_t kSceneLaneEpochFateCount = static_cast<std::size_t>(SceneLaneEpochFate::Count);

inline constexpr std::array<std::string_view, kSceneLaneEpochFateCount> kSceneLaneEpochFateNames{ "off", "fast", "first", "epoch_moved", "excluded_slot", "verify", "fetch" };

enum class SceneLaneMovedBy : std::uint8_t
{
    None,
    Surface,
    Collision,
    Device,
    Busy,
    Count,
};
inline constexpr std::size_t kSceneLaneMovedByCount = static_cast<std::size_t>(SceneLaneMovedBy::Count);

inline constexpr std::array<std::string_view, kSceneLaneMovedByCount> kSceneLaneMovedByNames{ "none", "surface", "collision", "device", "busy" };

struct SceneLaneEpochIo
{
    bool               on      = false;
    bool               decoded = false;
    SceneLaneEpochFate fate    = SceneLaneEpochFate::Off;
    SceneQueryCounts   counts;
    bool               newFrame = false;
    SceneLaneMovedBy   movedBy  = SceneLaneMovedBy::None;
    bool               renewed  = false;
    SuccessorOutcome   prefetch = SuccessorOutcome::None;
};

using SceneRenewJournalHook = void (*)();
void SetSceneRenewJournalHook(SceneRenewJournalHook hook) noexcept;

struct SceneDrawMissReport
{
    struct Reason
    {
        std::string   name;
        std::uint64_t count = 0, alone = 0;
    };

    std::uint64_t              classified = 0, compared = 0;
    std::uint64_t              nanoseconds = 0;
    std::uint64_t              notServed   = 0;
    std::uint64_t              noCoarse    = 0;
    std::uint64_t              identical   = 0;
    std::vector<Reason>        reasons;
    std::vector<std::uint64_t> stateLowWords, stateHighWords;

    std::string Format(std::size_t top = 16) const;
};

std::uint64_t SceneDrawCoarseIdentity(const IndexedBufferDrawInputs& inputs);

// Reuse content work only with equal draw bytes; geometry needs retained
// stream, equal attributes/index controls/bytes. Same recipe shares payloads.
// Catalog stays unchanged; other catalogs uncached, builds serialize.
class SceneBuildCache
{
public:
    static constexpr std::size_t kSweepBuilds        = 4096;
    static constexpr unsigned    kDrawMemoIdleSweeps = 3;

    explicit SceneBuildCache(std::shared_ptr<const SceneDrawCatalog> catalog);
    ~SceneBuildCache();
    SceneBuildCache(const SceneBuildCache&)            = delete;
    SceneBuildCache& operator=(const SceneBuildCache&) = delete;

    // Nothing bounds kept geometry; the sweep alone drops geometry no build used.
    std::size_t GeometryBytes();
    void        SeamGeometryBytes(std::size_t bytes);

    std::uint64_t Id() const noexcept
    {
        return id;
    }

    // Hits refresh float constants, user clip plane 0 and resolved texture IDs.
    // Turning it off drops its templates.
    void SetDrawMemo(bool enabled);
    // Second-miss admission exempts particle plans and failed template hits.
    void SetDrawMemoAdmission(bool afterSecondMiss);
    // 0 selects kDrawMemoIdleSweeps.
    void SetDrawMemoIdleSweeps(unsigned sweeps);
    // 0 selects the idle sweeps.
    void SetDrawMemoProvenIdleSweeps(unsigned sweeps);
    void SetDrawMemoSightings(bool enabled);
    // 0 turns the verify off.
    void SetDrawMemoVerifyInterval(std::uint32_t interval);
    void SetMissClassifier(bool enabled);
    // `reset` clears the counts and keeps the earlier keys.
    SceneDrawMissReport   MissReport(bool reset = false);
    SceneDrawMemoCounters DrawMemoCounters();
    void                  SetFastPath(bool enabled, std::uint32_t verifyInterval);
    void                  SetLeaderFast(bool enabled);
    SceneDrawFastCounters FastCounters(bool reset = false);
    void                  EnableParticlePlan(bool compare);
    // Returns the scene memo's byte charge, excluding the particle pool.
    std::size_t DrawMemoBytes();
    void        SeamDrawMemoBytes(std::size_t bytes, std::size_t particleBytes);

private:
    friend struct SceneBuildCacheAccess;
    const std::uint64_t                   id;
    std::mutex                            mutex;
    std::unique_ptr<SceneBuildCacheState> state;
};

bool LoadSceneDrawCatalog(const std::filesystem::path& directory, SceneDrawCatalog& catalog, std::string& error);
bool AdmitSceneDrawShaders(std::vector<NativeGameplayShaderInterface> shaders, SceneDrawCatalog& catalog, std::string& error);
// The digests are views of the catalog's.
std::vector<IndexedBufferPixelShader> ScenePixelShaders(const SceneDrawCatalog& catalog);
std::vector<std::string_view>         SceneDepthOnlyVertexShaders(const SceneDrawCatalog& catalog);
const SceneTargetForm*                FindSceneTargetForm(std::span<const std::uint32_t> registers);

bool BuildSceneDrawRecipe(const IndexedBufferDrawInputs& inputs, const SceneDrawCatalog& catalog, SceneDrawRecipe& recipe, std::string& error, LeaderTextureCache* cache = nullptr, SceneBuildCache* build = nullptr);
// 0x826AD150 patches depth-only declaration offsets for arguments.stride;
// 0x826ADD88 applies before GPU. Entry words are previous patch or initial
// templates, not this draw's executed words.
bool PatchDepthOnlyVertexFetch(const IndexedBufferDrawInputs& inputs, std::vector<std::uint8_t>& code, std::string& error);
// Depth-only draws need a listed VS after this draw's patch. If as-read words
// are listed but patched words are not, refuse; otherwise an unlisted draw is
// foreign(false, empty error).
bool BuildSceneDepthOnlyRecipe(const IndexedBufferDrawInputs& inputs, const SceneDrawCatalog& catalog, SceneDrawRecipe& recipe, std::string& error, SceneBuildCache* build = nullptr);
// With G+20 dirty 0x1E0000, 0x826ADD88 sets mode 5; on mode change, G+0x2ABF
// bit 3 clears color format. Exports needing linkage fail scene_depth_only_linkage.
// `overwroteProgram`, when given, reports that G+0x2920 and G+0x2924 were replaced.
bool CommitSceneDepthOnlyState(std::vector<std::uint8_t>& state, std::span<const std::uint8_t> vertexMetadata, std::string& error, bool* overwroteProgram = nullptr);
bool CheckSceneDepthOnlyState(std::span<std::uint32_t> registers, std::span<const SceneDrawShader* const> pair, const SceneTargetForm*& form, const SceneDrawShader*& entry, std::string& error);
bool BuildSceneDepthOnlyNative(const NativeGameplayDrawView& view, std::span<const std::uint8_t> effectiveState, const SceneDrawShader& entry, const SceneTargetForm& form, std::vector<NativeGameplayVertexAttribute> attributes, NativeDrawReplayRecipe& native, std::string& error);
bool BuildSceneDraw(const IndexedBufferDrawInputs& inputs, const SceneDrawCatalog& catalog, NativeDrawReplayRecipe& draw, std::string& detail, LeaderTextureCache* cache = nullptr, SceneBuildCache* build = nullptr);

inline constexpr std::string_view kSceneFamilyContract = "scene.corpus.v1";

std::vector<IndexedBufferPixelShader> SceneCorpusPixelShaders(const NativeCorpusPack& pack, const NativeCorpusFamily& family);

// `identity` is the VS as the guest holds it (ReadCorpusVertexIdentity).
// A cached draw must still satisfy its stage and constant checks.
bool BuildSceneCorpusDraw(const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& draw, std::string& detail, LeaderTextureCache* cache = nullptr, SceneBuildCache* build = nullptr);

NativeDrawFamily MakeSceneDrawFamily(ReadMemory read, std::shared_ptr<const SceneDrawCatalog> catalog);
// The pack must hold a "scene" family manifest that states kSceneFamilyContract.
NativeDrawFamily MakeSceneCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack);

class SceneCorpusFamily
{
public:
    struct Impl;

    explicit SceneCorpusFamily(std::shared_ptr<Impl> impl);

    NativeDrawFamilyResult operator()(const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail) const;

    enum class Repeat
    {
        Miss,
        Hit,
        HitVerify,
    };

    // States that exactly `earlier` families precede this one in the composition and that they are the
    // registry's, which decline a scene colour draw as a function of the inputs the fast table keys.
    // Any other composition has no fast table.
    void                       Vouch(std::size_t earlier) const;
    std::optional<std::size_t> Vouched() const;
    // A late miss can clear `draw`. A hit of an entry another family filed (OfferClaimedDraw)
    // sets `claimant` to that family's position.
    Repeat ServeRepeat(const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail, std::size_t& claimant) const;
    // The lane can replay pure texture queries across frames while their inputs hold. It rechecks stamps
    // and template facts on every root. Renewal fallback follows the chain's verification interval.
    SceneLaneServe ServeLane(const NativeDrawSubmission& submission, SceneLaneClock& clock, SceneLaneEpochIo& epoch, bool renew = false) const noexcept;
    // No counter, recency, stamp, journal or resolved-texture query moves. Takes the table only if it
    // is free and answers Busy otherwise.
    NativeDrawRepeatAnswer IdentifyRepeat(const NativeDrawRepeatQuery& query) const;
    void                   EndLookup(std::optional<std::size_t> claimedBy) const;
    void                   TimeFastStages(SceneDrawFastStages* sink) const;
    SceneDrawFastCounters  Counters(bool reset = false) const;
    std::uint64_t          LastServedSerial() const;
    bool                   EraseEntry(std::uint64_t serial) const;
    std::size_t            DrawMemoBytes() const;
    void                   Judge(const NativeDrawReplayRecipe& served, const std::string& servedDetail, const NativeDrawReplayRecipe& built, const std::string& builtDetail, bool wasBuilt) const;

private:
    friend class SceneClaimScope;
    std::shared_ptr<Impl> impl;
};

// ComposeNativeDrawFamilies opens it before lookup, so `epoch` is the shader epoch the draw's reads began in.
class SceneClaimScope
{
public:
    SceneClaimScope(const SceneCorpusFamily& scene, const NativeDrawSubmission& submission) noexcept;
    ~SceneClaimScope();
    SceneClaimScope(const SceneClaimScope&)            = delete;
    SceneClaimScope& operator=(const SceneClaimScope&) = delete;

    bool Armed() const noexcept
    {
        return armed;
    }

    static void Claimant(std::size_t position) noexcept;

private:
    bool armed = false;
};

bool SceneClaimActive() noexcept;
bool SceneVerifyingClaimedHit() noexcept;

bool SceneShaderReadsMatch(const ReadMemory& read, const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity);

struct ClaimedDrawFacts
{
    std::array<std::optional<std::uint32_t>, 2>          c0x;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> resolved;
    // Set by the offer to the immutable geometry payloads the filed template shares, for the caller to keep.
    NativeGameplayDecodedGeometry* geometry = nullptr;
    // Set by the offer when it filed an entry with the rebind option on, for the caller to attach (AttachLeaderCompanion).
    std::shared_ptr<const LeaderCompanion>* kept = nullptr;
    // Valid for the call; null where no companion is asked for.
    const LeaderGeometryQuery* query = nullptr;
};

std::array<std::uint32_t, 10> NativeIndexConversionControls(const NativeGameplayDrawView& view);

void OfferClaimedDraw(const IndexedBufferDrawInputs& inputs, const CorpusVertexIdentity& identity, const NativeDrawReplayRecipe& native, ClaimedDrawFacts facts);

const char* NativeRecipeDifference(const NativeDrawReplayRecipe& a, const NativeDrawReplayRecipe& b);
const char* NativeParticleRecipeDifference(const NativeDrawReplayRecipe& a, const NativeDrawReplayRecipe& b);
void        RefreshNativeRecipeConstants(std::span<const std::uint8_t> state, NativeDrawReplayRecipe& native);

void SetSceneCorpusDrawMemoIdleSweeps(unsigned sweeps);
void SetSceneCorpusDrawMemoProvenIdleSweeps(unsigned sweeps);
void SetSceneCorpusDrawMemoSightings(bool enabled);
void SetSceneCorpusLeaderFast(bool enabled);
// Rebinding requires leader fast draws and LeaderContentReuse. Turning it off drops the companions.
void SetSceneCorpusLeaderRebind(bool enabled);
bool SceneCorpusLeaderRebind() noexcept;
using SceneRebindHook = void (*)(int phase);
void                  SetSceneCorpusLeaderRebindHook(SceneRebindHook hook);
void                  SetSceneCorpusDrawMemo(bool enabled, std::uint32_t verifyInterval, bool classifyMisses = false, bool fast = true, std::uint32_t fastVerifyInterval = 0, bool keepFirstMiss = false);
void                  SetSceneLaneOptions(bool listedMemo, bool successorPrefetch) noexcept;
bool                  SceneLaneSuccessorPrefetchOn() noexcept;
SceneDrawMemoCounters SceneCorpusDrawMemoCounters();
SceneDrawFastCounters SceneCorpusDrawFastCounters(bool reset = false);
// Needs the draw memo and the fast table. The newest family publishes its counters, or clears the
// handle when disabled; they are read without the scene cache's lock.
void                      SetSceneCorpusParticlePlan(bool enabled, bool compare);
SceneParticlePlanCounters SceneCorpusParticlePlanCounters();
using SceneParticleHook = void (*)(int stage);
void SetSceneParticleHook(SceneParticleHook hook) noexcept;
using SceneParticleReferenceSeam = void (*)(NativeDrawReplayRecipe& reference);
void                                              SetSceneParticleReferenceSeam(SceneParticleReferenceSeam seam) noexcept;
void                                              SetSceneCorpusDrawMemoBytesSeam(std::size_t bytes, std::size_t particleBytes = 0) noexcept;
std::vector<std::optional<NativeResolvedTexture>> SceneParticleFrozenAnswers(std::span<const std::pair<std::array<std::uint32_t, 6>, std::optional<NativeResolvedTexture>>> frozen,
                                                                             std::span<const std::array<std::uint32_t, 6>>                                                  asked);
LeaderFastCounters                                SceneCorpusLeaderFastCounters();
SceneDrawMissReport                               SceneCorpusDrawMissReport(bool reset = false);
// The sink must outlive the use.
void                         SetSceneCorpusDrawFastStages(SceneDrawFastStages* sink);
NativeDrawRepeatAnswer       SceneCorpusIdentifyRepeat(const NativeDrawRepeatQuery& query);
NativeDrawFamilyRegistration SceneDrawFamily();

} // namespace rerevved::gpu::guest_d3d
