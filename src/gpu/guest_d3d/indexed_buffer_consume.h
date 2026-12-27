#pragma once

#include "indexed_buffer_gate.h"
#include "native_draw_hook.h"
#include "stack_guard.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct PPCContext;

namespace rerevved::gpu::guest_d3d
{

class IRingStubMemory;

// The body calls 0x826ADD88, the only path to the render-register caches, the
// shader-record id and the variant records, only when the low word of the
// dirty qword at G+0x10 has a bit of this mask.
inline constexpr std::uint32_t kIndexedBufferDirtyLowOffset  = 0x14;
inline constexpr std::uint32_t kIndexedBufferCursorOffset    = 0x30;
inline constexpr std::uint32_t kIndexedBufferSoftLimitOffset = 0x38;
inline constexpr std::uint32_t kIndexedBufferTileEndOffset   = 0x33CC;
// The device block a tiled prepass root must not alias: the dirty words through the tile list header
// and its cursor and end, which the root's prologue, ring stores and tile record can reach.
inline constexpr std::uint32_t kIndexedBufferPrepassDeviceSpan = 0x33D0;
// The pointer whose words at +0 and +24 the root loads into a ring command.
inline constexpr std::uint32_t kIndexedBufferStatePointerOffset = 0x3094;
inline constexpr std::uint32_t kIndexedBufferDirtyLowMask       = 0x1E0000;

// Tiled tripwires, read from G at entry: G+0x33B0 != 0 (BeginTiling sets it from G+0x33B8, g123:12816-12817, and
// EndTiling clears it), G+0x31AC == 0, and clear byte G+0x2ABD & 0x20 (0x8269B818 sets it on allocation
// failure, g93:12876). The mode byte shares its word with the tiling byte at G+0x2ABC.
inline constexpr std::uint32_t kIndexedBufferBracketOffset = 0x33B0;
inline constexpr std::uint32_t kIndexedBufferPendingOffset = 0x31AC;
inline constexpr std::uint32_t kIndexedBufferModeWord      = 0x2ABC;
inline constexpr std::uint32_t kIndexedBufferModeFailed    = 0x20;

constexpr bool IndexedBufferTiledStateHolds(std::uint32_t bracketWord, std::uint32_t pendingWord, std::uint32_t modeWord) noexcept
{
    return bracketWord != 0 && pendingWord == 0 && ((modeWord >> 16) & kIndexedBufferModeFailed) == 0;
}

enum class IndexedBufferTiledState : std::uint8_t
{
    Holds,
    Tripped,
    Unreadable,
};

// The dirty guards, read from G at entry (g111 = 0x826ADD88): G+0x2ABE bit 0x40, the recorded alternate VS
// flag, must be clear; 0x826ADD88 clears it only on some paths (g111:13488, 13620).
inline constexpr std::uint32_t kIndexedBufferPixelShaderOffset  = 0x3194;
inline constexpr std::uint32_t kIndexedBufferVertexShaderOffset = 0x3198;
inline constexpr std::uint32_t kIndexedBufferModeControlOffset  = 0x2954;
inline constexpr std::uint32_t kIndexedBufferVertexFlagsOffset  = 872;
inline constexpr std::uint32_t kIndexedBufferDirtyPixel         = 0x100000;
inline constexpr std::uint32_t kIndexedBufferRecordedShader     = 0x4000;     // G+0x2ABE bit 0x40 in the word at G+0x2ABC
inline constexpr std::uint32_t kIndexedBufferZPrepass           = 0x40000000; // G+0x2ABC bit 0x40 in that word

// Dirty vertex-fetch patch (dirty bit 0x80000, function 0x826ADD88): g111:13454-13523 calls 0x826ADC48;
// g155:12794-12902 patches through 0x826AD150. Variant record at VS+40+416*v: tag +0, stride bytes +8 and +16.
// Wrapper stride: (stride >> 2) & 0xFF in byte G+0x30F0, the most-significant byte of the first word (g63:13087-13091).
inline constexpr std::uint32_t kIndexedBufferVertexDeclOffset   = 0x2E2C;
inline constexpr std::uint32_t kIndexedBufferStreamOffset       = 0x30F0;
inline constexpr std::uint32_t kIndexedBufferDeclMaskOffset     = 32;
inline constexpr std::uint32_t kIndexedBufferDeclTagOffset      = 48;
inline constexpr std::uint32_t kIndexedBufferFetchCacheOffset   = 40;
inline constexpr std::uint32_t kIndexedBufferFetchCacheStride   = 416;
inline constexpr std::uint32_t kIndexedBufferVertexAlternate    = 0x20;       // VS header word +872
inline constexpr std::uint32_t kIndexedBufferVertexNoPatch      = 0x40;       // VS header word +872
inline constexpr std::uint32_t kIndexedBufferFetchCommandBuffer = 0x8000;     // G+0x2ABE bit 0x80
inline constexpr std::uint32_t kIndexedBufferFetchNoPatch       = 0x80000000; // G+0x2ABC bit 0x80

enum class IndexedBufferDirtyState : std::uint8_t
{
    Holds,
    Recorded,
    ModeToggle,
    ZPrepass,
    VertexFetch,
    Unreadable,
};

// `dirtyLow` is the big-endian word at G+0x14 as the verdict read it. `stream0`
// is the byte a user-pointer wrapper's nested call stores at G+0x30F0 first.
IndexedBufferDirtyState CheckIndexedBufferDirtyState(IndexedBufferWordReader read, const std::uint8_t* base, std::uint32_t graphics, std::uint32_t dirtyLow, std::optional<std::uint8_t> stream0 = std::nullopt) noexcept;

// The entry function's own frame is 208 bytes (stwu r1,-208(r1), g148:13093); a call with fewer bytes
// between r1 and the stack limit is refused (stack_guard.h).
inline constexpr std::uint32_t  kIndexedBufferDeviceSpan = kIndexedBufferBracketOffset + 4;
inline constexpr StackFootprint kIndexedBufferStackFootprint{ 0, kIndexedBufferDeviceSpan, 208 };

// Called after the reach and the device words are tested, so each pointer word is known not to be in the reach.
template <class Read>
bool IndexedBufferStackObjectsOverlap(const Read& read, const StackReach& reach, std::uint32_t g)
{
    const std::uint64_t vertex       = std::uint64_t{ g } + kIndexedBufferVertexShaderOffset;
    std::uint32_t       vertexObject = 0;
    if (vertex <= 0xFFFFFFFFULL - 3 && read(static_cast<std::uint32_t>(vertex), vertexObject))
    {
        if (StackReachesObject(reach, vertexObject, kIndexedBufferVertexFlagsOffset, 4))
            return true;
        for (std::uint32_t variant = 0; variant < 2; ++variant)
            if (StackReachesObject(reach, vertexObject, kIndexedBufferFetchCacheOffset + variant * kIndexedBufferFetchCacheStride, 24))
                return true;
    }
    return StackReachesPointee(read, reach, std::uint64_t{ g } + kIndexedBufferVertexDeclOffset, kIndexedBufferDeclMaskOffset, 20);
}

enum class IndexedBufferFallback : std::uint8_t
{
    Dispatcher,
    Nested,
    Stubs,
    StackOverlap,
    Tiling,
    TiledPrepass, // tiling byte 0x61 with its cvar on, and a test of the PrepassRefusal list failed
    Unreadable,
    StateDirty,
    DirtyRecorded,
    DirtyMode,
    DirtyZPrepass,
    DirtyVertexFetch, // the vertex-fetch guard rejected the root
    DirtyStore,
    TiledState,
    Diagnostics,
    Reservation,
};
inline constexpr std::size_t kIndexedBufferFallbackCount = static_cast<std::size_t>(IndexedBufferFallback::Reservation) + 1;

inline constexpr std::array<std::string_view, kIndexedBufferFallbackCount> kIndexedBufferFallbackNames{
    "dispatcher",
    "nested",
    "stubs",
    "stack_overlap",
    "tiling",
    "tiled_prepass",
    "unreadable",
    "state_dirty",
    "dirty_recorded",
    "dirty_mode",
    "dirty_zprepass",
    "dirty_vertex_fetch",
    "dirty_store",
    "tiled_state",
    "diagnostics",
    "reservation",
};

// The cvar native_consume_indexed_buffer while ring stub services are published;
// a consume does nothing without them.
bool IndexedBufferConsumeRequested() noexcept;
// The cvar native_consume_indexed_buffer_tiled, effective only with the one above.
bool IndexedBufferTiledConsumeRequested() noexcept;
// The cvar native_consume_indexed_buffer_tiled_prepass, effective only with the tiled cvar.
bool IndexedBufferTiledPrepassRequested() noexcept;
// The cvar native_consume_indexed_buffer_dirty, effective only with the base cvar.
bool IndexedBufferDirtyConsumeRequested() noexcept;
// The cvar native_consume_dirty_vertex_fetch, shared by the IndexedBuffer entry and the
// user-pointer wrappers; effective only with the dirty cvar of the entry that reads it.
bool DirtyVertexFetchConsumeRequested() noexcept;
// The cvar native_consume_indexed_buffer_fetch_miss, effective only with the dirty cvar.
bool IndexedBufferFetchMissRequested() noexcept;

// What a fetch miss replay does when a store it proved writable fails: by default it terminates, as the other replays whose Original is forbidden.
using FetchMissFaultHandler = void (*)() noexcept;
void SetFetchMissFaultHandler(FetchMissFaultHandler handler) noexcept;

struct IndexedBufferFolds
{
    bool          fetchMiss    = false;
    bool          tiledPrepass = false;
    std::uint32_t indexCount   = 0;
};

enum class ModeFoldGuard : std::uint8_t
{
    Extent,
    ZPrepass,
    ColorCopy, // G+0x2ABF bit 8 also writes G+0x2884
    Route,     // the linkage does not match the fold, the route forbids patching, or the declaration is absent
    Miss,
    Import, // 0x826ADE84 or 0x826ADFBC would reach KeBugCheck
    Sticky, // 0x826ADEE4 would set G+0x2ABE bit 8
    Ring,
};
inline constexpr std::size_t                                       kModeFoldGuardCount = static_cast<std::size_t>(ModeFoldGuard::Ring) + 1;
inline constexpr std::array<std::string_view, kModeFoldGuardCount> kModeFoldGuardNames{ "extent", "z_prepass", "color_copy", "route", "miss", "import", "sticky", "ring" };

struct ModeFoldReplay
{
    std::optional<std::uint32_t> shadow28, control, inlineModes;
    std::uint64_t                first = 0, second = 0;
    std::uint32_t                shadow24 = 0, shadow20 = 0, stampAddress = 0, stamp = 0;
};

constexpr std::uint32_t LinkageFrameWord(std::uint32_t vs8, std::uint32_t vs14, std::uint32_t ps14) noexcept
{
    if (((vs8 >> 24) & 7) == 7 || (vs14 & 0x40000) || (ps14 & 0x20000))
        return vs8;
    const auto outputs = ps14 & 0x1F;
    return (vs8 & ~0x00F00000U) | (((outputs ? outputs - 1 : 0) & 0xF) << 20);
}

// The first guard that rejected fetch-miss replay, whatever the final draw verdict. Extent also covers any
// read the earlier tests need.
enum class FetchMissRefusal : std::uint8_t
{
    Dirty,
    ZPrepass,
    Variant, // no PS and VS header bit 0x20: the call is for the alternate variant, not variant 0
    Inline,  // 0x826ADA38 copies the VS inline on a linkage mismatch, or when the VS has nonzero outputs and no PS
    Import,  // 0x826ADE84 or 0x826ADFBC would reach KeBugCheck
    Sticky,  // 0x826ADEE4 would set G+0x2ABE bit 8
    FreshId, // the declaration has no ID: 0x826ADC48 allocates one
    Busy,    // the selected variant's record is in flight: 0x826ADA38 copies the VS inline
    Ring,
    Stack,
    Alias, // an unsafe overlap, mixed physical views, or an address range beyond guest memory
    Extent,
    Plan,
};
inline constexpr std::size_t kFetchMissRefusalCount = static_cast<std::size_t>(FetchMissRefusal::Plan) + 1;

inline constexpr std::array<std::string_view, kFetchMissRefusalCount> kFetchMissRefusalNames{
    "dirty",
    "z_prepass",
    "variant",
    "inline",
    "import",
    "sticky",
    "fresh_id",
    "busy",
    "ring",
    "stack",
    "alias",
    "extent",
    "plan",
};

enum class PrepassRefusal : std::uint8_t
{
    IndexCount, // more than 65535 indices: the root loops and the entry words describe only the first pass
    StackReach,
    AliasRing, // the Original's ring stores at cursor + 4 and + 8 land in the device block
    Cursor,
    AliasStatePointer, // the pointer at G+0x3094, or a word at offset 0 or 24 from it, lies in the device block
    AliasTileRecord,   // the 16-byte tile record at G+0x33C8 lands in the device block
    TileRecord,
    DirtyOff,
    DirtyRecorded,
    DirtyMode,
    DirtyZPrepass,
    DirtyVertexFetch,
    DirtyStore,
};
inline constexpr std::size_t kPrepassRefusalCount = static_cast<std::size_t>(PrepassRefusal::DirtyStore) + 1;

inline constexpr std::array<std::string_view, kPrepassRefusalCount> kPrepassRefusalNames{
    "index_count",
    "stack_reach",
    "alias_ring",
    "cursor",
    "alias_state_pointer",
    "alias_tile_record",
    "tile_record",
    "dirty_off",
    "dirty_recorded",
    "dirty_mode",
    "dirty_zprepass",
    "dirty_vertex_fetch",
    "dirty_store",
};

// The guest word stores of a primary reusable miss in one 0x826ADD88, in guest order: the patch routine
// 0x826AD150 writes each planned slot; 0x826ADC48 stores the declaration ID and the 16 key bytes; 0x826ADD88
// stores G+0x2924, G+0x2920 and the stamp G+0x2A9C at VS+64, the fence read at replay time.
struct FetchMissReplay
{
    std::vector<std::pair<std::uint32_t, std::uint32_t>> stores;
    std::uint32_t                                        fenceAddress = 0, stampAddress = 0;
};

// Flush pending at entry: the cursor G+0x30 above the soft limit G+0x38, compared unsigned as 0x826ADD88
// does. Consumers refuse that case.
constexpr bool RingFlushPending(std::uint32_t cursor, std::uint32_t soft) noexcept
{
    return cursor > soft;
}

// True when two addresses at or above 0xA0000000 (views of one physical heap) lie in different views. Nothing maps one view
// onto another here, so the fetch miss route refuses such a set as `alias`; lower addresses never count.
bool GuestAddressesMixViews(std::span<const std::uint64_t> addresses) noexcept;

// 0x826AC6C8 (rerevved_recomp.101.cpp:12733), which 0x826ADD88 calls first under dirty bit 0x20000, even with no VS.
struct HizScalars
{
    std::uint32_t stored = 0;
    std::uint32_t b      = 0;
    bool          u      = false;
    bool          z      = false;
};

constexpr HizScalars ComputeHizScalars(std::uint32_t modes, std::uint32_t a, std::uint32_t o, std::uint32_t e4c, std::uint32_t ps8) noexcept
{
    const std::uint32_t h = (modes >> 8) & 0xFF, p = (ps8 >> 27) & 1, t = (e4c >> 20) & 0xFFF;
    const std::uint32_t b = ((h >> 5) & (a >> 1)) & 1, x = (o & ~1U) | b, m = (a >> 4) & 7;
    const bool          s = (x & 0x10) ? (m == 4 || m == 6 || m == 2) : (m == 1 || m == 3 || m == 2);
    std::uint32_t       u = (t & 2) ? (x & 1) & ((a >> 1) & 1) & (1 - p) & (s ? 1 : 0) : t & 1;
    if ((t & 2) && (a & 1))
    {
        if (a & 0xE3800)
            u = 0;
        if ((a & 0x80) && (a & 0xE3800000))
            u = 0;
    }
    const std::uint32_t y = (x & ~2U) | (u << 1);
    const bool          z = !u && (a & 2) && (a & 4) && (m == 7 || m == 5 || ((y & 0x10) ? (m == 1 || m == 3) : (m == 4 || m == 6)));
    return { y, b, u != 0, z };
}

// The first failed test names it; Extent also covers an unreadable, unwritable, misaligned or aliased word.
enum class DirtyStoreGuard : std::uint8_t
{
    Extent,
    HizEmit,    // 0x826AC6C8 would clear G+0x2ABD bit 4 and emit ring words (refused only for a root a fold or the fetch miss route serves)
    HizPending, // 0x826AC6C8 would set G+0x2ABD bit 4 (refused only for such a root)
    Sticky,     // 0x826ADEE4 would set G+0x2ABE bit 8 (refused only for such a root)
    Ring,
    InlineCopy, // 0x826ADD88 would copy the VS inline (G+0x2ABE bit 0x80, G+0x2ABC bit 0x80 with a patchable VS, a linkage difference, or a busy miss)
    BugCheck,   // 0x826ADD88 would reach KeBugCheck 245 (G+0x34C0 is 0 and the VS or PS flag 0x10 is set)
};
inline constexpr std::size_t                                         kDirtyStoreGuardCount = static_cast<std::size_t>(DirtyStoreGuard::BugCheck) + 1;
inline constexpr std::array<std::string_view, kDirtyStoreGuardCount> kDirtyStoreGuardNames{ "extent", "hiz_emit", "hiz_pending", "sticky", "ring", "inline_copy", "bugcheck" };

// Planned only with native_consume_indexed_buffer_tiled_prepass on.
struct DirtyStoreReplay
{
    std::optional<std::uint32_t> hiz;
    std::optional<std::uint32_t> shadow28;
    std::optional<std::uint64_t> first, second;
    std::optional<std::uint32_t> shadow24, shadow20;
    std::uint32_t                stampAddress = 0, stamp = 0; // stampAddress 0: no stamp; otherwise it takes the fence G+0x2A9C read at plan time
    // The byte stores of G+0x2ABD (0x826AC6C8) and G+0x2ABE (0x826ADEE4), as bits of the word G+0x2ABC.
    bool          modesWord = false;
    std::uint32_t modesSet = 0, modesClear = 0;
    std::uint8_t  modelled = 0;
};

inline constexpr std::uint8_t kDirtyModelledHizEmit = 1, kDirtyModelledHizPending = 2, kDirtyModelledSticky = 4;

struct ConsumeShape
{
    bool                            tiled       = false;
    bool                            dirty       = false;
    bool                            vertexFetch = false;
    std::optional<ModeFoldReplay>   modeFold;
    std::optional<ModeFoldGuard>    modeFoldRefused;
    std::optional<FetchMissReplay>  fetchMiss;
    std::optional<FetchMissRefusal> fetchMissRefused;
    std::optional<std::uint8_t>     tilingByte;
    std::optional<PrepassRefusal>   prepassRefused;
    std::optional<DirtyStoreReplay> dirtyStores;
    std::optional<DirtyStoreGuard>  dirtyStoreRefused;
    bool                            prepassCvar = false;
};

// Empty verdict permits consume. Tests run in order: dispatcher, nested, stubs, stack before reads, tiling,
// dirty guards, tiled tripwires, diagnostics. `indexCount` is r7; a 0x61 root over 65535 indices loops and
// keeps Original.
std::optional<IndexedBufferFallback> IndexedBufferConsumeVerdict(const NativeDrawScope& scope, std::uint32_t graphics, bool diagnostics, ConsumeShape& shape, std::uint32_t indexCount = 0) noexcept;

struct NativeDrawRootView;

// Validate all ten word destinations and reads before any dirty replay store.
bool PreflightDrawDirtyClear(const NativeDrawRootView& root, std::uint32_t graphics) noexcept;
// Requires a successful preflight and lease.
void ReplayDrawDirtyClear(const NativeDrawRootView& root, std::uint32_t graphics, bool rearm) noexcept;

// User stride differs when (stride >> 2) & 0xFF != G+0x2E38 and G+0x3198 is
// nonzero; g63:13087-13107/g151:12803-12824 then call 0x826ADD88.
inline constexpr std::uint32_t kIndexedBufferStrideByteOffset = 0x2E38;
inline constexpr std::uint32_t kIndexedBufferStrideDirty      = 0x80000;

struct EntryStride
{
    bool          inStack = false;
    std::uint32_t value   = 0;
};

// `overlaps` is called with the reach, the open root and `context` once the device words are tested, and
// returns true to refuse.
struct StackObjects
{
    bool (*overlaps)(const StackReach& reach, const NativeDrawRootView& root, const void* context) noexcept = nullptr;
    const void* context                                                                                     = nullptr;
};

// Shared consume tests exclude diagnostics. Stack/object guards precede other
// guest reads; wrapper stride may add dirty state before dirty guards. Success
// returns open root and shape; refusal clears shape.
std::optional<IndexedBufferFallback> ConsumeStateVerdict(const NativeDrawScope& scope,
                                                         std::uint32_t          graphics,
                                                         bool                   tiledCvar,
                                                         bool                   dirtyCvar,
                                                         bool                   vertexFetchCvar,
                                                         bool                   linkageCvar,
                                                         IndexedBufferFolds     folds,
                                                         const EntryStride*     stride,
                                                         const StackFrame&      frame,
                                                         const StackFootprint&  footprint,
                                                         const StackObjects&    objects,
                                                         NativeDrawRootView&    root,
                                                         ConsumeShape&          shape) noexcept;

// Consumed dirty-vertex-fetch observer runs before hook return and must not
// store guest memory. stride is wrapper entry stride, null for IndexedBuffer
// whose stream 0 stride is G+0x30F0 byte.
struct VertexFetchConsume
{
    const NativeDrawRootView* root     = nullptr;
    std::uint32_t             graphics = 0;
    const EntryStride*        stride   = nullptr;
};

using VertexFetchConsumeObserver = void (*)(const VertexFetchConsume&) noexcept;
void SetVertexFetchConsumeObserver(VertexFetchConsumeObserver observer) noexcept;
void NoteVertexFetchConsume(const VertexFetchConsume& consume) noexcept;
void NoteVertexFetchConsume(std::uint32_t graphics, const EntryStride* stride) noexcept;

// False, counting nothing, when the cvar is off or ring stub services are unpublished.
bool ConsumeIndexedBuffer(const NativeDrawScope& scope, const PPCContext& ctx, bool diagnostics) noexcept;

#if REREVVED_DEVELOPER
// The arm 0x826ADD88 takes for a live VS under dirty bit 0x80000 (0x826AE090..0x826AE13C). Sticky, Linkage
// and Busy copy the VS inline through 0x826ADA38.
enum class FetchRoute : std::uint8_t
{
    Sticky,  // G+0x2ABE bit 0x80, with no linkage difference
    Linkage, // low 19 linkage bits differ, or with no PS the VS has nonzero low five linkage bits
    NoPatch,
    Hit, // the patch guard returned Holds after the linkage, sticky and declaration checks
    Reusable,
    FreshId,
    Busy, // the selected variant is still in flight
    Unreadable,
};
inline constexpr std::size_t kFetchRouteCount = static_cast<std::size_t>(FetchRoute::Unreadable) + 1;

inline constexpr std::array<std::string_view, kFetchRouteCount> kFetchRouteNames{
    "sticky",
    "linkage",
    "no_patch",
    "hit",
    "reusable",
    "fresh_id",
    "busy",
    "unreadable",
};

FetchRoute ClassifyFetchRoute(IndexedBufferWordReader read, const std::uint8_t* base, std::uint32_t graphics, std::optional<std::uint8_t> stream0) noexcept;

// Indexed by (livePs * 2 + fBit) * kFetchRouteCount + route; fBit is G+0x2ABF bit 8.
inline constexpr std::size_t kModeRowCount = 4 * kFetchRouteCount;
std::size_t                  ClassifyModeRow(IndexedBufferWordReader read, const std::uint8_t* base, std::uint32_t graphics) noexcept;

inline constexpr std::array<std::string_view, 8> kFetchMissNextNames{ "reusable_ok", "fresh_id", "inline", "busy", "hiz", "alias", "extent", "other" };
inline constexpr std::size_t                     kFetchMissNextCount = kFetchMissNextNames.size();
inline constexpr std::array<std::string_view, 5> kFetchMissHizNames{ "emit", "pending", "double", "plain", "unknown" };
inline constexpr std::size_t                     kFetchMissHizCount = kFetchMissHizNames.size();

struct IndexedBufferConsumeCounts
{
    std::uint64_t                                          consumed                 = 0;
    std::uint64_t                                          consumedTiled            = 0;
    std::uint64_t                                          consumedTiledPrepass     = 0;
    std::uint64_t                                          consumedDirty            = 0;
    std::uint64_t                                          consumedDirtyVertexFetch = 0;
    std::array<std::uint64_t, kIndexedBufferFallbackCount> fallback{};
    std::array<std::uint64_t, kFetchRouteCount>            fetchRoute{};
    std::array<std::uint64_t, kModeRowCount>               modeRow{};
    std::array<std::uint64_t, 3>                           modeFold{};
    std::array<std::uint64_t, kModeFoldGuardCount>         modeFoldRefused{};
    std::uint64_t                                          fetchMissServed = 0;
    std::uint64_t                                          fetchMissFailed = 0;
    std::array<std::uint64_t, kFetchMissRefusalCount>      fetchMissRefused{};
    std::array<std::uint64_t, kPrepassRefusalCount>        prepassRefused{};
    std::array<std::uint64_t, kDirtyStoreGuardCount>       dirtyStoreRefused{};
    std::array<std::uint64_t, kDirtyStoreGuardCount>       dirtyStoreRefusedPrepass{};
    std::uint64_t                                          consumedHizEmit = 0, consumedHizPending = 0, consumedSticky = 0;
    std::array<std::uint64_t, 16>                          fetchMissDirtySet{};
    std::array<std::uint64_t, kFetchMissNextCount>         fetchMissNext{};
    std::array<std::uint64_t, kFetchMissHizCount>          fetchMissHiz{};
    std::array<std::uint64_t, 16>                          dirtyModeSet{};
};

IndexedBufferConsumeCounts TakeIndexedBufferConsumeCounts() noexcept;
std::string                FormatIndexedBufferConsumeCounts(const IndexedBufferConsumeCounts& counts);
#endif

// Bracket header 0x33C0:chunk G+0x33C4, cursor+0x33C8 virtual(0x8269C170,
// g45:12856-12864). Chunk next word precedes 16-byte records from+4 to
// cursor(g148:13577-13606); interior pointers use C0000000, not header.
inline constexpr std::uint32_t kTileListChunkOffset  = 0x33C4;
inline constexpr std::uint32_t kTileListCursorOffset = 0x33C8;
inline constexpr std::uint32_t kTileRecordBytes      = 16;

struct TileListShape
{
    std::uint64_t records    = 0;
    bool          empty      = false;
    bool          misaligned = false;
};

// A misaligned list counts as neither empty nor any records.
constexpr TileListShape ClassifyTileList(std::uint32_t chunk, std::uint32_t cursor) noexcept
{
    const std::uint64_t first = static_cast<std::uint64_t>(chunk) + 4;
    if (cursor < first || (cursor - first) % kTileRecordBytes != 0)
        return { 0, false, true };
    const std::uint64_t records = (cursor - first) / kTileRecordBytes;
    return { records, records == 0, false };
}

#if REREVVED_DEVELOPER
struct TileListCounts
{
    std::uint64_t records    = 0;
    std::uint64_t empty      = 0;
    std::uint64_t misaligned = 0;
};

bool           TileListObservationRequested() noexcept;
void           ObserveTileList(IRingStubMemory& memory, std::uint32_t graphics) noexcept;
void           NoteTileList(const TileListShape& shape) noexcept;
TileListCounts TakeTileListCounts() noexcept;
std::string    FormatTileListCounts(const TileListCounts& counts);
#else
constexpr bool TileListObservationRequested() noexcept
{
    return false;
}

inline void ObserveTileList(IRingStubMemory&, std::uint32_t) noexcept
{
}
#endif

} // namespace rerevved::gpu::guest_d3d
