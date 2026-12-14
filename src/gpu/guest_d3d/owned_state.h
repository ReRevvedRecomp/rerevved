#pragma once

#include "shadow_reads.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

// native_owned_state_compare: a host copy of the device-shadow words a stored draw could be found from,
// tracking declared writes and compared with the live shadow at eligible outer draw roots. Words read live
// (fetch and sampler words, shader constants, dirty words, mode bits, tiling words) are not part of it.

// Bytes of the 0x3500-byte shadow. Every owned range ends on a word, except the stream stride bytes,
// which fill whole words together.
struct OwnedRange
{
    std::uint16_t begin = 0, size = 0;
};

enum class OwnedGroup : std::uint8_t
{
    Targets,
    Stream,
    Index,
    VertexShader,
    PixelShader,
    Declaration,
    Texture,
    Viewport,
    Scissor,
    RenderState,
};
inline constexpr std::size_t kOwnedGroupCount = static_cast<std::size_t>(OwnedGroup::RenderState) + 1;

inline constexpr std::array<std::string_view, kOwnedGroupCount> kOwnedGroupNames{
    "targets",
    "stream",
    "index",
    "vertex_shader",
    "pixel_shader",
    "declaration",
    "texture",
    "viewport",
    "scissor",
    "render_state",
};

// The stage count is the span 0x3100..0x3167 up to the viewport; no code in the title bounds it, so it is unproven.
inline constexpr unsigned kOwnedStreams = 16, kOwnedTextureStages = 26;
inline constexpr unsigned kCellTargets = 0, kCellStream = 1, kCellIndex = kCellStream + kOwnedStreams, kCellVertexShader = kCellIndex + 1, kCellPixelShader = kCellVertexShader + 1,
                          kCellDeclaration = kCellPixelShader + 1, kCellTexture = kCellDeclaration + 1, kCellViewport = kCellTexture + kOwnedTextureStages, kCellScissor = kCellViewport + 1,
                          kCellRegister = kCellScissor + 1;

// Read live and left out: bool and int constants, user clip planes, float constants, the resolve copy registers
// 0x2A18..0x2A47 and the unread block 0x2964..0x29B7. 0x2898 is a known gap: it has unhooked writers
// (0x82698AA8, 0x826B1DA0), so it is read live and only tallied.
inline constexpr std::array<OwnedRange, 8> kOwnedRegisterRanges{ {
    { 0x2880, 24 },
    { 0x289C, 36 },
    { 0x28C0, 12 },
    { 0x28CC, 84 },
    { 0x2920, 20 },
    { 0x2934, 48 },
    { 0x29B8, 96 },
    { 0x2A48, 8 },
} };
inline constexpr std::uint16_t             kOwnedGapOffset = 0x2898;

inline constexpr unsigned kOwnedCellCount = kCellRegister + static_cast<unsigned>(kOwnedRegisterRanges.size());
static_assert(kOwnedCellCount <= 64);

using OwnedMask = std::uint64_t;

constexpr OwnedMask OwnedCellBit(unsigned cell) noexcept
{
    return OwnedMask(1) << cell;
}

inline constexpr OwnedMask kOwnedAllCells      = (OwnedMask(1) << kOwnedCellCount) - 1;
inline constexpr OwnedMask kOwnedRegisterCells = kOwnedAllCells & ~((OwnedMask(1) << kCellRegister) - 1);

struct OwnedCellDef
{
    std::array<OwnedRange, 2> ranges{};
    std::uint8_t              count = 0;
    OwnedGroup                group = OwnedGroup::Targets;
};

constexpr OwnedCellDef OwnedCellDefOf(unsigned cell) noexcept
{
    if (cell == kCellTargets)
        return { { OwnedRange{ 0x3098, 20 } }, 1, OwnedGroup::Targets };
    if (cell < kCellIndex)
    {
        const auto stream = static_cast<std::uint16_t>(cell - kCellStream);
        return { { OwnedRange{ static_cast<std::uint16_t>(0x30AC + 4 * stream), 4 }, OwnedRange{ static_cast<std::uint16_t>(0x30F0 + stream), 1 } }, 2, OwnedGroup::Stream };
    }
    if (cell == kCellIndex)
        return { { OwnedRange{ 0x3094, 4 } }, 1, OwnedGroup::Index };
    if (cell == kCellVertexShader)
        return { { OwnedRange{ 0x3198, 4 } }, 1, OwnedGroup::VertexShader };
    if (cell == kCellPixelShader)
        return { { OwnedRange{ 0x3194, 4 } }, 1, OwnedGroup::PixelShader };
    if (cell == kCellDeclaration)
        return { { OwnedRange{ 0x2E2C, 4 } }, 1, OwnedGroup::Declaration };
    if (cell < kCellViewport)
        return { { OwnedRange{ static_cast<std::uint16_t>(0x3100 + 4 * (cell - kCellTexture)), 4 } }, 1, OwnedGroup::Texture };
    if (cell == kCellViewport)
        return { { OwnedRange{ 0x3168, 24 } }, 1, OwnedGroup::Viewport };
    if (cell == kCellScissor)
        return { { OwnedRange{ 0x3184, 16 } }, 1, OwnedGroup::Scissor };
    return { { kOwnedRegisterRanges[cell - kCellRegister] }, 1, OwnedGroup::RenderState };
}

constexpr std::size_t OwnedPackedBytes(OwnedMask mask) noexcept
{
    std::size_t bytes = 0;
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
        if (mask & OwnedCellBit(cell))
        {
            const auto def = OwnedCellDefOf(cell);
            for (unsigned i = 0; i < def.count; ++i)
                bytes += def.ranges[i].size;
        }
    return bytes;
}

inline constexpr std::size_t kOwnedPackedBytes = OwnedPackedBytes(kOwnedAllCells);

struct OwnedRuns
{
    std::array<OwnedRange, kOwnedCellCount * 2> runs{};
    std::size_t                                 count    = 0;
    std::size_t                                 bytes    = 0;
    std::size_t                                 overlaps = 0;
};

constexpr OwnedRuns MakeOwnedRuns() noexcept
{
    OwnedRuns                                   out;
    std::array<OwnedRange, kOwnedCellCount * 2> all{};
    std::size_t                                 n = 0;
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
    {
        const auto def = OwnedCellDefOf(cell);
        for (unsigned i = 0; i < def.count; ++i)
            all[n++] = def.ranges[i];
    }
    for (std::size_t i = 1; i < n; ++i)
        for (std::size_t j = i; j > 0 && all[j].begin < all[j - 1].begin; --j)
        {
            const auto swap = all[j];
            all[j]          = all[j - 1];
            all[j - 1]      = swap;
        }
    for (std::size_t i = 0; i < n; ++i)
    {
        if (i && all[i].begin < all[i - 1].begin + all[i - 1].size)
            ++out.overlaps;
        if (out.count && all[i].begin == out.runs[out.count - 1].begin + out.runs[out.count - 1].size)
            out.runs[out.count - 1].size = static_cast<std::uint16_t>(out.runs[out.count - 1].size + all[i].size);
        else
            out.runs[out.count++] = all[i];
        out.bytes += all[i].size;
    }
    return out;
}

inline constexpr OwnedRuns kOwnedRuns = MakeOwnedRuns();
static_assert(kOwnedRuns.bytes == kOwnedPackedBytes);
static_assert(kOwnedRuns.overlaps == 0, "two owned ranges share a byte");

static_assert(kOwnedRuns.runs[kOwnedRuns.count - 1].begin + kOwnedRuns.runs[kOwnedRuns.count - 1].size <= kShadowBytes);

constexpr bool OwnedRunsWordAligned() noexcept
{
    for (std::size_t i = 0; i < kOwnedRuns.count; ++i)
        if ((kOwnedRuns.runs[i].begin & 3) || (kOwnedRuns.runs[i].size & 3))
            return false;
    return true;
}

static_assert(OwnedRunsWordAligned());

inline constexpr std::uint8_t kOwnedNoGroup = 0xFF;

constexpr std::array<std::uint8_t, kShadowWords> MakeOwnedWordGroups() noexcept
{
    std::array<std::uint8_t, kShadowWords> out{};
    for (auto& group : out)
        group = kOwnedNoGroup;
    for (unsigned cell = 0; cell < kOwnedCellCount; ++cell)
    {
        const auto def = OwnedCellDefOf(cell);
        for (unsigned i = 0; i < def.count; ++i)
            for (std::size_t at = def.ranges[i].begin; at < std::size_t(def.ranges[i].begin) + def.ranges[i].size; ++at)
                out[at >> 2] = static_cast<std::uint8_t>(def.group);
    }
    return out;
}

inline constexpr auto kOwnedWordGroups = MakeOwnedWordGroups();

constexpr bool OwnedWordOwned(std::size_t offset) noexcept
{
    return offset < kShadowBytes && kOwnedWordGroups[offset >> 2] != kOwnedNoGroup;
}

// The id is kept per byte as the last writer of it.
enum class OwnedSite : std::uint8_t
{
    Snapshot,
    Resync,
    SetRenderTarget,
    SetDepthStencil,
    SetTexture,
    SetStreamSource,
    SetIndices,
    SetVertexShader,
    SetPixelShader,
    SetVertexDeclaration,
    SetViewport,
    ViewportBody,
    ScissorBody,
    RenderState,
    Clear,
    ClearInner,
    Resolve,
    TilingBegin,
    TilingEnd,
    SetPredication,
    DeviceReset,
    DeviceRelease,
    DrawIndexedOriginal,
    DrawIndexedUpOriginal,
    DrawNonindexedUpOriginal,
    DrawSink,
    Lowerer,
    ReplayDirtyStores,
    ReplayModeFold,
    ReplayFetchMiss,
    UiReplay,
};
inline constexpr std::size_t kOwnedSiteCount = static_cast<std::size_t>(OwnedSite::UiReplay) + 1;

inline constexpr std::array<std::string_view, kOwnedSiteCount> kOwnedSiteNames{
    "snapshot",
    "resync",
    "set_render_target",
    "set_depth_stencil",
    "set_texture",
    "set_stream_source",
    "set_indices",
    "set_vertex_shader",
    "set_pixel_shader",
    "set_vertex_declaration",
    "set_viewport",
    "viewport_body",
    "scissor_body",
    "render_state",
    "clear",
    "clear_inner",
    "resolve",
    "tiling_begin",
    "tiling_end",
    "set_predication",
    "device_reset",
    "device_release",
    "draw_indexed_original",
    "draw_indexed_up_original",
    "draw_nonindexed_up_original",
    "draw_sink",
    "lowerer",
    "replay_dirty_stores",
    "replay_mode_fold",
    "replay_fetch_miss",
    "ui_replay",
};

enum class OwnedPath : std::uint8_t
{
    IndexedBufferConsumed,
    IndexedUpConsumed,
    NonindexedUpConsumed,
    LowererConsumed,
    ClearConsumed,
    ResolveConsumed,
    SetPredicationConsumed,
    RingStubConsumed,
    Swap,
    LaneRoot,
    ClearEnter,
    ClearOriginal,
    ResolveEnter,
    ResolveOriginal,
    SetPredicationEnter,
    SetPredicationOriginal,
    LowererEnter,
    LowererOriginal,
};
inline constexpr std::size_t kOwnedPathCount = static_cast<std::size_t>(OwnedPath::LowererOriginal) + 1;

inline constexpr std::array<std::string_view, kOwnedPathCount> kOwnedPathNames{
    "indexed_buffer_consumed",
    "indexed_up_consumed",
    "nonindexed_up_consumed",
    "lowerer_consumed",
    "clear_consumed",
    "resolve_consumed",
    "set_predication_consumed",
    "ring_stub_consumed",
    "swap",
    "lane_root",
    "clear_enter",
    "clear_original",
    "resolve_enter",
    "resolve_original",
    "set_predication_enter",
    "set_predication_original",
    "lowerer_enter",
    "lowerer_original",
};

enum class OwnedDrawKind : std::uint8_t
{
    IndexedBuffer,
    IndexedUp,
    NonindexedUp,
    Lowerer,
    Sink,
};
inline constexpr std::size_t                                       kOwnedDrawKindCount = static_cast<std::size_t>(OwnedDrawKind::Sink) + 1;
inline constexpr std::array<std::string_view, kOwnedDrawKindCount> kOwnedDrawKindNames{ "indexed_buffer", "indexed_up", "nonindexed_up", "lowerer", "sink" };

// Values are the words as the guest stores them (most significant byte first).
struct OwnedMismatchEvent
{
    std::uint16_t offset = 0;
    OwnedGroup    group  = OwnedGroup::Targets;
    OwnedSite     site   = OwnedSite::Snapshot;
    std::uint32_t before = 0, after = 0, caller = 0;
};

inline constexpr std::size_t kOwnedMaxEvents = 4, kOwnedMaxLoggedPairs = 16, kOwnedMaxThreads = 8, kOwnedMaxPairs = 512;

struct OwnedCompareResult
{
    std::uint32_t                                   mismatchedWords = 0;
    std::uint32_t                                   eventCount      = 0;
    std::array<OwnedMismatchEvent, kOwnedMaxEvents> events{};
};

struct OwnedForeignEvent
{
    std::uint16_t offset = 0;
    OwnedSite     site   = OwnedSite::Snapshot;
};

struct OwnedForeignResult
{
    std::uint32_t                                  words      = 0;
    std::uint32_t                                  eventCount = 0;
    std::array<OwnedForeignEvent, kOwnedMaxEvents> events{};
};

struct OwnedTopOffset
{
    std::uint16_t offset = 0;
    OwnedSite     site   = OwnedSite::Snapshot;
    std::uint64_t count  = 0;
};

struct OwnedStateCounts
{
    std::uint64_t                                  compares = 0, mismatchedCompares = 0, mismatchedWords = 0;
    std::array<std::uint64_t, kOwnedDrawKindCount> comparesByKind{};
    std::array<std::uint64_t, kOwnedGroupCount>    mismatchByGroup{};
    std::array<std::uint64_t, kOwnedSiteCount>     refreshBySite{};
    std::array<std::uint64_t, kOwnedPathCount>     paths{};
    std::uint64_t                                  snapshots = 0, deviceChanges = 0, invalidations = 0, unreadable = 0;
    std::uint64_t                                  refreshes = 0, crossThreadRefreshes = 0, crossThreadCompares = 0;
    // Compares and refreshes that ran while a write scope of another thread was open or began: the compare is
    // dropped and the refresh is applied and counted here.
    std::uint64_t overlapCompares = 0, overlapRefreshes = 0;
    std::uint64_t gapChanges = 0;
    // Words that changed during a write scope outside the words its hook declares. The copy keeps them, so the
    // next compare counts them as mismatches too.
    std::uint64_t scopeForeignChanges = 0, foreignPairOverflow = 0;
    std::uint64_t scopeArenaExhausted = 0;
    std::uint64_t pairOverflow        = 0;
    std::uint32_t threads = 0, threadOverflow = 0;
    std::uint32_t compareThread = 0;
};

// Not synchronised: the process-wide functions below hold a mutex, and a test drives one object from one
// thread. `shadow` is an array of kShadowBytes bytes indexed by offset.
class OwnedState
{
public:
    OwnedState();

    bool Valid() const noexcept
    {
        return valid;
    }

    std::uint32_t Device() const noexcept
    {
        return device;
    }

    void Snapshot(std::uint32_t graphics, const std::uint8_t* shadow, OwnedSite site, std::uint32_t thread) noexcept;
    void Refresh(const std::uint8_t* shadow, OwnedMask mask, OwnedSite site, std::uint32_t thread) noexcept;
    void RefreshRange(const std::uint8_t* shadow, std::uint32_t offset, std::uint32_t size, OwnedSite site, std::uint32_t thread) noexcept;
    // A scope over a call whose written words are only known to lie in the cells of `declared`. `entry` is every
    // owned byte packed as Pack makes them before the call. Each changed byte of a declared cell takes `site` as
    // its writer unless an inner scope already took it; a changed byte outside them is left for the next compare.
    OwnedForeignResult RefreshChanged(const std::uint8_t* shadow, const std::uint8_t* entry, OwnedMask declared, OwnedSite site, std::uint32_t thread) noexcept;
    void               Invalidate(OwnedSite site, std::uint32_t thread) noexcept;
    OwnedCompareResult Compare(OwnedDrawKind kind, const std::uint8_t* shadow, std::uint32_t caller, std::uint32_t thread) noexcept;

    void NotePath(OwnedPath path) noexcept
    {
        ++counts.paths[static_cast<std::size_t>(path)];
    }

    void NoteUnreadable() noexcept
    {
        ++counts.unreadable;
    }

    void NoteOverlapCompare() noexcept
    {
        ++counts.overlapCompares;
    }

    void NoteOverlapRefresh() noexcept
    {
        ++counts.overlapRefreshes;
    }

    void NoteArenaExhausted() noexcept
    {
        ++counts.scopeArenaExhausted;
    }

    static void Pack(const std::uint8_t* shadow, std::uint8_t* out) noexcept;

    OwnedStateCounts            Counts() const noexcept;
    std::vector<OwnedTopOffset> Top(std::size_t limit) const;
    std::vector<OwnedTopOffset> ForeignTop(std::size_t limit) const;

    OwnedSite LastSiteAt(std::size_t offset) const noexcept
    {
        return lastSite[offset];
    }

private:
    struct ThreadCount
    {
        std::uint32_t id        = 0;
        std::uint64_t refreshes = 0, compares = 0;
    };

    struct PairCount
    {
        std::uint16_t offset = 0;
        OwnedSite     site   = OwnedSite::Snapshot;
        bool          used   = false;
        std::uint64_t count  = 0;
    };

    void NoteThread(std::uint32_t thread, bool compare) noexcept;
    void TakeCell(unsigned cell, const std::uint8_t* shadow, OwnedSite site) noexcept;
    void TakeWord(std::size_t word, const std::uint8_t* shadow) noexcept;
    void AddPair(std::array<PairCount, kOwnedMaxPairs>& table, std::uint64_t& overflow, std::uint16_t offset, OwnedSite site) noexcept;
    bool ReserveLog(std::array<std::uint32_t, kOwnedMaxLoggedPairs>& list, std::size_t& listCount, std::uint16_t offset, OwnedSite site) noexcept;

    bool                                            valid  = false;
    std::uint32_t                                   device = 0;
    std::array<std::uint8_t, kShadowBytes>          copy{};
    std::array<OwnedSite, kShadowBytes>             lastSite{};
    std::array<std::uint8_t, 4>                     gapCopy{};
    std::array<PairCount, kOwnedMaxPairs>           pairs{};
    std::array<PairCount, kOwnedMaxPairs>           foreignPairs{};
    std::array<std::uint32_t, kOwnedMaxLoggedPairs> logged{};
    std::array<std::uint32_t, kOwnedMaxLoggedPairs> foreignLogged{};
    std::size_t                                     loggedCount = 0, foreignLoggedCount = 0;
    std::array<ThreadCount, kOwnedMaxThreads>       threads{};
    std::size_t                                     threadCount = 0;
    OwnedStateCounts                                counts;
};

using OwnedShadowReader = bool (*)(std::uint32_t graphics, const OwnedRange* ranges, std::size_t count, std::uint8_t* shadow) noexcept;

// Set once at startup, before guest code runs. Callers check the flag before entering write scopes.
extern std::atomic<bool> ownedStateEnabled;
void                     SetOwnedStateCompare(bool enabled, OwnedShadowReader reader) noexcept;

[[nodiscard]] inline bool OwnedStateEnabled() noexcept
{
    return ownedStateEnabled.load(std::memory_order_relaxed);
}

// Another thread's compare or refresh that meets an open write scope cannot tell the write from a missed
// one, so it is counted apart. Thread exit releases scopes a skipped destructor (ExitThread) left open; a
// thread terminated from outside is not covered.
struct OwnedScopeToken
{
    std::uint64_t seq = 0, own = 0;
    std::uint32_t otherActive = 0;
};

OwnedScopeToken OwnedStateScopeEnter() noexcept;
bool            OwnedStateScopeOverlapped(const OwnedScopeToken& token) noexcept;
void            OwnedStateScopeLeave() noexcept;

void             OwnedStateRefresh(std::uint32_t graphics, OwnedSite site, OwnedMask mask, bool overlapped = false) noexcept;
void             OwnedStateRefreshRange(std::uint32_t graphics, OwnedSite site, std::uint32_t offset, std::uint32_t size, bool overlapped = false) noexcept;
bool             OwnedStateGather(std::uint32_t graphics, std::uint8_t* packed) noexcept;
void             OwnedStateRefreshChanged(std::uint32_t graphics, OwnedSite site, OwnedMask declared, const std::uint8_t* entry, bool overlapped = false) noexcept;
void             OwnedStateRelease(std::uint32_t graphics, OwnedSite site) noexcept;
void             OwnedStateNoteArenaExhausted() noexcept;
bool             OwnedStateRootEnter(OwnedDrawKind kind, std::uint32_t graphics, std::uint32_t caller) noexcept;
void             OwnedStateRootLeave() noexcept;
void             OwnedStateNotePath(OwnedPath path) noexcept;
void             OwnedStateResetForTest() noexcept;
OwnedStateCounts SnapshotOwnedStateCounts() noexcept;
std::string      FormatOwnedState(const OwnedStateCounts& counts, const std::vector<OwnedTopOffset>& top, const std::vector<OwnedTopOffset>& foreign);
std::string      FormatOwnedState();
// The same without ever waiting on the process mutex: when it is busy, `*busy` is set and the fields are only
// the counters kept in atomics (compares, mismatched words, overlap compares, foreign changes).
std::string FormatOwnedStateBounded(bool* busy);

inline void NoteOwnedPath(OwnedPath path) noexcept
{
    if (OwnedStateEnabled()) [[unlikely]]
        OwnedStateNotePath(path);
}

// A host store of the word at `address` made by `write`. `owned` is the option flag read once by the
// enclosing hook, replay or draw. With it on, the store runs as a write scope and, once it succeeded,
// refreshes the affected owned word or seeds the copy for a new device.
template <class Write>
bool OwnedStoreWord(bool owned, std::uint32_t graphics, std::uint32_t address, OwnedSite site, Write&& write) noexcept
{
    if (!owned || address < graphics || address - graphics >= kShadowBytes) [[likely]]
        return write();
    const auto token = OwnedStateScopeEnter();
    const bool ok    = write();
    if (ok)
        OwnedStateRefreshRange(graphics, site, address - graphics, 4, OwnedStateScopeOverlapped(token));
    OwnedStateScopeLeave();
    return ok;
}

// Entry bytes of the open write scopes of this thread, a stack: the scopes keep no buffer of their own, so a
// scope with the option off holds a few words.
inline constexpr std::size_t kOwnedArenaBytes = 16384;

struct OwnedEntryArena
{
    std::array<std::uint8_t, kOwnedArenaBytes> bytes;
    std::size_t                                top = 0;
};

inline thread_local OwnedEntryArena ownedEntryArena;

// Held across a guest call: afterwards every range of each cell of `full` is read back. The cells of `diff`
// are those the call is declared to write when its words are not known: changed bytes inside them are taken,
// a change outside is only counted. A call that unwinds by an exception refreshes nothing.
class [[nodiscard]] OwnedWriteScope
{
public:
    OwnedWriteScope(OwnedSite site, std::uint32_t graphics, OwnedMask full, OwnedMask diff) noexcept
    : graphics(graphics)
    , full(full)
    , diff(diff)
    , site(site)
    {
        if (OwnedStateEnabled()) [[unlikely]]
            Begin();
    }

    ~OwnedWriteScope()
    {
        if (active) [[unlikely]]
            End();
    }

    OwnedWriteScope(const OwnedWriteScope&)            = delete;
    OwnedWriteScope& operator=(const OwnedWriteScope&) = delete;

    void Note(OwnedPath path) const noexcept
    {
        if (active) [[unlikely]]
            OwnedStateNotePath(path);
    }

private:
    void Begin() noexcept
    {
        active    = true;
        unwinding = std::uncaught_exceptions();
        token     = OwnedStateScopeEnter();
        if (diff)
        {
            if (ownedEntryArena.top + kOwnedPackedBytes <= ownedEntryArena.bytes.size())
            {
                entry = ownedEntryArena.bytes.data() + ownedEntryArena.top;
                ownedEntryArena.top += kOwnedPackedBytes;
                entryValid = OwnedStateGather(graphics, entry);
            }
            else
                OwnedStateNoteArenaExhausted();
        }
    }

    void End() noexcept
    {
        if (std::uncaught_exceptions() <= unwinding)
        {
            const bool overlapped = OwnedStateScopeOverlapped(token);
            if (full)
                OwnedStateRefresh(graphics, site, full, overlapped);
            if (diff && entryValid)
                OwnedStateRefreshChanged(graphics, site, diff, entry, overlapped);
        }
        if (entry)
            ownedEntryArena.top -= kOwnedPackedBytes;
        OwnedStateScopeLeave();
    }

    std::uint32_t   graphics;
    OwnedMask       full, diff;
    OwnedSite       site;
    bool            active     = false;
    bool            entryValid = false;
    int             unwinding  = 0;
    std::uint8_t*   entry      = nullptr;
    OwnedScopeToken token;
};

// The outermost root of a thread compares the copy with the device before anything of the draw reads the
// shadow or refreshes it; nested draws only count.
class [[nodiscard]] OwnedRootScope
{
public:
    OwnedRootScope(OwnedDrawKind kind, std::uint32_t graphics, std::uint32_t caller) noexcept
    {
        if (OwnedStateEnabled()) [[unlikely]]
            active = OwnedStateRootEnter(kind, graphics, caller);
    }

    ~OwnedRootScope()
    {
        if (active) [[unlikely]]
            OwnedStateRootLeave();
    }

    OwnedRootScope(const OwnedRootScope&)            = delete;
    OwnedRootScope& operator=(const OwnedRootScope&) = delete;

    void Note(OwnedPath path) const noexcept
    {
        if (active) [[unlikely]]
            OwnedStateNotePath(path);
    }

private:
    bool active = false;
};

} // namespace rerevved::gpu::guest_d3d
