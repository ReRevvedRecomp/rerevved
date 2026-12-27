#include "indexed_buffer_consume.h"

#include "drain_census.h"
#include "indexed_buffer_gate.h"
#include "lean_hooks.h"
#include "lowerer_consume.h"
#include "native_draw_dispatch.h"
#include "original_census.h"
#include "owned_state.h"
#include "ring_stubs.h"
#include "user_pointer_consume.h"
#include "vertex_fetch_replay.h"

#include <rex/cvar.h>
#include <rex/ppc/context.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <exception>
#include <format>
#include <mutex>
#include <span>

REXCVAR_DEFINE_BOOL(native_consume_indexed_buffer,
                    true,
                    "ReRevved",
                    "On by default for renderer=native with native_ring_stubs: skip the IndexedBuffer draw entry's Original on untiled roots whose "
                    "dirty low word has no bit of 0x1E0000 and no diagnostic needs its body")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(native_consume_indexed_buffer_tiled,
                    true,
                    "ReRevved",
                    "On by default, with native_consume_indexed_buffer: also skip the IndexedBuffer draw entry's Original on roots whose tiling byte is "
                    "exactly 0x21 when the bracket tripwires hold")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(native_consume_indexed_buffer_dirty,
                    true,
                    "ReRevved",
                    "On by default, with native_consume_indexed_buffer: also skip the IndexedBuffer draw entry's Original on roots with a dirty bit "
                    "of 0x1E0000 when the shader-state guards hold")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(native_consume_dirty_vertex_fetch,
                    false,
                    "ReRevved",
                    "Off by default, with the dirty cvars of the IndexedBuffer entry and the user-pointer wrappers: also skip Original on dirty roots whose "
                    "Original would patch the VS vertex fetch microcode, which the host re-derives from the shader's templates; while off, such roots fall back as dirty_vertex_fetch")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(native_consume_indexed_buffer_fetch_miss,
                    true,
                    "ReRevved",
                    "On by default, with native_consume_indexed_buffer_dirty: also skip the IndexedBuffer draw entry's Original on a primary reusable vertex fetch miss of a root "
                    "whose only dirty bit is 0x80000, after replaying the vertex fetch patch, the record and cache stores and the stamp 0x826ADD88 would make; "
                    "a root that fails a guard keeps its Original, counted by reason")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(native_consume_indexed_buffer_tiled_prepass,
                    true,
                    "ReRevved",
                    "On by default, with native_consume_indexed_buffer_tiled: also skip the IndexedBuffer draw entry's Original on roots whose tiling byte is "
                    "exactly 0x61 (the tiled byte with the Z prepass bit) when the bracket tripwires and the dirty guards hold, the ring cursor is "
                    "not above its soft limit, the 16-byte tile record fits the list, the call has at most 65535 indices, and the stack, the ring words, "
                    "the tile record and the pointer at G+0x3094 do not alias the device block; other 0x61 roots keep their Original, counted as tiled_prepass; "
                    "it also makes every consumed dirty root (0x21 and untiled too) replay the stores of 0x826ADD88 it can model and keep its Original where it cannot")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rerevved::gpu::guest_d3d
{

namespace
{

#if REREVVED_DEVELOPER
std::array<LeanCounter, 16>                                   consumedCounts{};
std::array<LeanCounter, kIndexedBufferFallbackCount>          fallbackCounts{};
std::array<LeanCounter, kFetchRouteCount>                     fetchRouteCounts{};
std::array<LeanCounter, kModeRowCount>                        modeRowCounts{};
std::array<LeanCounter, 3>                                    modeFoldCounts{};
std::array<LeanCounter, kModeFoldGuardCount>                  modeFoldRefusedCounts{};
LeanCounter                                                   listRecords, listEmpty, listMisaligned;
LeanCounter                                                   fetchMissFailedCount;
std::array<LeanCounter, kFetchMissRefusalCount>               fetchMissRefusedCounts{};
LeanCounter                                                   consumedPrepassCount;
std::array<LeanCounter, kPrepassRefusalCount>                 prepassRefusedCounts{};
std::array<std::array<LeanCounter, kDirtyStoreGuardCount>, 2> dirtyStoreRefusedCounts{};
std::array<LeanCounter, 3>                                    dirtyStoreModelledCounts{};
std::array<LeanCounter, 16>                                   fetchMissDirtySetCounts{};
std::array<LeanCounter, 16>                                   dirtyModeDirtySetCounts{};
std::array<LeanCounter, kFetchMissNextCount>                  fetchMissNextCounts{};
std::array<LeanCounter, kFetchMissHizCount>                   fetchMissHizCounts{};
#endif
std::atomic<VertexFetchConsumeObserver> vertexFetchObserver{ nullptr };
std::atomic<FetchMissFaultHandler>      fetchMissFault{ nullptr };

void noteConsumed([[maybe_unused]] bool tiled, [[maybe_unused]] bool dirty, [[maybe_unused]] bool vertexFetch, [[maybe_unused]] bool fetchMissServed, [[maybe_unused]] bool prepass) noexcept
{
#if REREVVED_DEVELOPER
    if (prepass)
        LeanAdd(consumedPrepassCount, 1);
    LeanAdd(consumedCounts[(tiled ? 1 : 0) | (dirty ? 2 : 0) | (vertexFetch ? 4 : 0) | (fetchMissServed ? 8 : 0)], 1);
#endif
}

void noteFallback([[maybe_unused]] IndexedBufferFallback reason) noexcept
{
#if REREVVED_DEVELOPER
    LeanAdd(fallbackCounts[static_cast<std::size_t>(reason)], 1);
#endif
}

void noteRefusal([[maybe_unused]] IndexedBufferFallback verdict, [[maybe_unused]] const ConsumeShape& shape) noexcept
{
#if REREVVED_DEVELOPER
    if (verdict == IndexedBufferFallback::TiledPrepass && shape.prepassRefused)
    {
        if (*shape.prepassRefused == PrepassRefusal::DirtyStore && shape.dirtyStoreRefused)
            LeanAdd(dirtyStoreRefusedCounts[1][static_cast<std::size_t>(*shape.dirtyStoreRefused)], 1);
        else
            LeanAdd(prepassRefusedCounts[static_cast<std::size_t>(*shape.prepassRefused)], 1);
        return;
    }
    if (verdict == IndexedBufferFallback::DirtyStore && shape.dirtyStoreRefused)
    {
        LeanAdd(dirtyStoreRefusedCounts[0][static_cast<std::size_t>(*shape.dirtyStoreRefused)], 1);
        return;
    }
#endif
    noteFallback(verdict);
}

} // namespace

void SetFetchMissFaultHandler(FetchMissFaultHandler handler) noexcept
{
    fetchMissFault.store(handler, std::memory_order_release);
}

void SetVertexFetchConsumeObserver(VertexFetchConsumeObserver observer) noexcept
{
    vertexFetchObserver.store(observer, std::memory_order_release);
}

void NoteVertexFetchConsume(const VertexFetchConsume& consume) noexcept
{
    if (const auto observer = vertexFetchObserver.load(std::memory_order_acquire)) [[unlikely]]
        observer(consume);
}

void NoteVertexFetchConsume(std::uint32_t graphics, const EntryStride* stride) noexcept
{
    if (vertexFetchObserver.load(std::memory_order_acquire)) [[unlikely]]
    {
        const auto root = CurrentNativeDrawRoot();
        NoteVertexFetchConsume({ &root, graphics, stride });
    }
}

bool IndexedBufferConsumeRequested() noexcept
{
    return RingStubsPublished() && REXCVAR_GET(native_consume_indexed_buffer);
}

bool DirtyVertexFetchConsumeRequested() noexcept
{
    return REXCVAR_GET(native_consume_dirty_vertex_fetch);
}

bool IndexedBufferFetchMissRequested() noexcept
{
    return REXCVAR_GET(native_consume_indexed_buffer_fetch_miss);
}

bool IndexedBufferTiledConsumeRequested() noexcept
{
    return REXCVAR_GET(native_consume_indexed_buffer_tiled);
}

bool IndexedBufferTiledPrepassRequested() noexcept
{
    return REXCVAR_GET(native_consume_indexed_buffer_tiled_prepass);
}

bool IndexedBufferDirtyConsumeRequested() noexcept
{
    return REXCVAR_GET(native_consume_indexed_buffer_dirty);
}

namespace
{

struct WordSource
{
    IndexedBufferWordReader     reader = nullptr;
    const std::uint8_t*         base   = nullptr;
    const NativeDrawDeviceView* device = nullptr;

    explicit operator bool() const noexcept
    {
        return reader != nullptr;
    }

    bool operator()(std::uint32_t address, std::uint32_t& value) const
    {
        return (device && device->Word(address, value)) || reader(base, address, value);
    }
};

WordSource RootWords(const NativeDrawRootView& root) noexcept
{
    return { root.read, root.base, &root.device };
}

IndexedBufferGate RootGate(const NativeDrawRootView& root, std::uint32_t graphics, std::uint8_t* tilingByte) noexcept
{
    std::uint32_t word = 0;
    if (!root.Read(graphics + kIndexedBufferTilingOffset, word))
        return IndexedBufferGate::Unreadable;
    return IndexedBufferGateFromWord(word, tilingByte);
}

IndexedBufferTiledState CheckTiledState(const WordSource& read, std::uint32_t graphics) noexcept
{
    std::uint32_t bracket = 0, pending = 0, mode = 0;
    if (!read(graphics + kIndexedBufferBracketOffset, bracket) || !read(graphics + kIndexedBufferPendingOffset, pending) || !read(graphics + kIndexedBufferModeWord, mode))
        return IndexedBufferTiledState::Unreadable;
    return IndexedBufferTiledStateHolds(bracket, pending, mode) ? IndexedBufferTiledState::Holds : IndexedBufferTiledState::Tripped;
}

IndexedBufferDirtyState CheckVertexFetchPatch(const WordSource& read, std::uint32_t graphics, std::uint32_t vertex, std::uint32_t pixel, std::uint32_t modes, std::optional<std::uint8_t> stream0) noexcept
{
    if (modes & (kIndexedBufferFetchCommandBuffer | kIndexedBufferFetchNoPatch))
        return IndexedBufferDirtyState::Holds;
    const auto word = [&](std::uint64_t address, std::uint32_t& out)
    {
        return address <= 0xFFFFFFFFULL - 3 && read(static_cast<std::uint32_t>(address), out);
    };
    const auto pair = [&](std::uint64_t address, std::uint64_t& out)
    {
        std::uint32_t high = 0, low = 0;
        if (!word(address, high) || !word(address + 4, low))
            return false;
        out = static_cast<std::uint64_t>(high) << 32 | low;
        return true;
    };
    std::uint32_t decl = 0, flags = 0;
    if (!word(static_cast<std::uint64_t>(graphics) + kIndexedBufferVertexDeclOffset, decl))
        return IndexedBufferDirtyState::Unreadable;
    if (!decl)
        return IndexedBufferDirtyState::Holds;
    if (!word(static_cast<std::uint64_t>(vertex) + kIndexedBufferVertexFlagsOffset, flags))
        return IndexedBufferDirtyState::Unreadable;
    if (flags & kIndexedBufferVertexNoPatch)
        return IndexedBufferDirtyState::Holds;
    const std::uint64_t record    = static_cast<std::uint64_t>(vertex) + kIndexedBufferFetchCacheOffset + (!pixel && (flags & kIndexedBufferVertexAlternate) ? kIndexedBufferFetchCacheStride : 0);
    std::uint32_t       recordTag = 0, declTag = 0;
    std::uint64_t       recorded0 = 0, recorded1 = 0, mask0 = 0, mask1 = 0, stream[2]{};
    if (!word(record, recordTag) || !word(static_cast<std::uint64_t>(decl) + kIndexedBufferDeclTagOffset, declTag) || !pair(record + 8, recorded0) || !pair(record + 16, recorded1) ||
        !pair(static_cast<std::uint64_t>(decl) + kIndexedBufferDeclMaskOffset, mask0) || !pair(static_cast<std::uint64_t>(decl) + kIndexedBufferDeclMaskOffset + 8, mask1) ||
        !pair(static_cast<std::uint64_t>(graphics) + kIndexedBufferStreamOffset, stream[0]) || !pair(static_cast<std::uint64_t>(graphics) + kIndexedBufferStreamOffset + 8, stream[1]))
        return IndexedBufferDirtyState::Unreadable;
    if (stream0)
        stream[0] = (stream[0] & 0x00FFFFFFFFFFFFFFULL) | static_cast<std::uint64_t>(*stream0) << 56;
    const bool hit = recordTag == declTag && (((recorded0 ^ stream[0]) & mask0) | ((recorded1 ^ stream[1]) & mask1)) == 0;
    return hit ? IndexedBufferDirtyState::Holds : IndexedBufferDirtyState::VertexFetch;
}

// r27 of 0x826ADD88 (0x826ADE70, 0x826ADFB8) for a live VS; empty when a word is unreadable.
std::optional<bool> FetchLinkageDiffers(const WordSource& read, std::uint32_t graphics) noexcept
{
    const auto word = [&](std::uint64_t address, std::uint32_t& out)
    {
        return address <= 0xFFFFFFFFULL - 3 && read(static_cast<std::uint32_t>(address), out);
    };
    std::uint32_t vertex = 0, pixel = 0, flags = 0, offset = 0, linkage = 0;
    if (!read || !word(std::uint64_t{ graphics } + kIndexedBufferVertexShaderOffset, vertex) || !word(std::uint64_t{ graphics } + kIndexedBufferPixelShaderOffset, pixel) ||
        !word(std::uint64_t{ vertex } + kIndexedBufferVertexFlagsOffset, flags))
        return std::nullopt;
    const bool alternate = !pixel && (flags & kIndexedBufferVertexAlternate);
    if (!word(std::uint64_t{ vertex } + 896 + (alternate ? 8 : 0), offset) || !word(std::uint64_t{ vertex } + offset + 872 + 20, linkage))
        return std::nullopt;
    if (!pixel)
        return (linkage & 0x1F) != 0;
    std::uint32_t pixelLinkage = 0;
    if (!word(std::uint64_t{ pixel } + 64, offset) || !word(std::uint64_t{ pixel } + offset + 40 + 20, pixelLinkage))
        return std::nullopt;
    return ((linkage ^ pixelLinkage) & 0x7FFFF) != 0;
}

// A skipped body's device, ring and frame stores must be unable to change a word it reads, as in the
// user-pointer wrappers' guards.
std::optional<ModeFoldGuard> CheckModeFold(const NativeDrawRootView& root, const StackReach& reach, std::uint32_t g, std::uint32_t dirtyLow, bool toggle, ModeFoldReplay& replay) noexcept
{
    using Guard     = ModeFoldGuard;
    const auto read = [&root](std::uint32_t address, std::uint32_t& value)
    {
        return root.Read(address, value);
    };
    std::uint32_t modes = 0, vsWord = 0, psWord = 0, control = 0, decl = 0, cursor = 0, limit = 0, stamp = 0, stream[4]{};
    if (!root.write || !root.writable || !read(g + kIndexedBufferModeWord, modes) || !read(g + kIndexedBufferVertexShaderOffset, vsWord) || !read(g + kIndexedBufferPixelShaderOffset, psWord) ||
        !read(g + kIndexedBufferModeControlOffset, control) || !read(g + kIndexedBufferVertexDeclOffset, decl) || !read(g + 0x30, cursor) || !read(g + 0x34, limit) || !read(g + 0x2A9C, stamp))
        return Guard::Extent;
    for (std::uint32_t i = 0; i < 4; ++i)
        if (!read(g + kIndexedBufferStreamOffset + i * 4, stream[i]))
            return Guard::Extent;
    if (modes & kIndexedBufferZPrepass)
        return Guard::ZPrepass;
    if (modes & 8)
        return Guard::ColorCopy;
    if (modes & (kIndexedBufferFetchCommandBuffer | kIndexedBufferFetchNoPatch))
        return Guard::Route;
    const auto pointed = [&](std::uint64_t address, std::uint32_t& value)
    {
        const auto overlaps = [address](std::uint64_t low, std::uint64_t high)
        {
            return address < high && low < address + 4;
        };
        return address <= UINT32_MAX - 3 && !(address & 3) && !reach.Overlaps(address, 4) && !overlaps(g, std::uint64_t{ g } + kIndexedBufferDeviceSpan) && !overlaps(cursor, limit) &&
               read(static_cast<std::uint32_t>(address), value);
    };
    const auto span = [&pointed](std::uint64_t address, std::uint32_t bytes)
    {
        for (std::uint32_t offset = 0; offset < bytes; offset += 4)
        {
            std::uint32_t value = 0;
            if (!pointed(address + offset, value))
                return false;
        }
        return true;
    };
    const std::uint64_t vs = vsWord, ps = psWord;
    std::uint32_t       vsFlags = 0, vsOffset = 0, vs8 = 0, vsC = 0, vs14 = 0, psFlags = 0, psOffset = 0, ps8 = 0, psC = 0, ps14 = 0, ps18 = 0, bound = 0;
    if (!pointed(vs + kIndexedBufferVertexFlagsOffset, vsFlags))
        return Guard::Extent;
    const bool alternate = !ps && (vsFlags & kIndexedBufferVertexAlternate);
    if (!pointed(vs + 0x380 + (alternate ? 8 : 0), vsOffset))
        return Guard::Extent;
    const auto model = vs + vsOffset + 0x368;
    if (!pointed(model + 8, vs8) || !pointed(model + 0xC, vsC) || !pointed(model + 0x14, vs14))
        return Guard::Extent;
    if (ps)
    {
        if (!pointed(ps + 0x28, psFlags) || !pointed(ps + 0x40, psOffset))
            return Guard::Extent;
        const auto pixelModel = ps + psOffset + 0x28;
        if (!pointed(pixelModel + 8, ps8) || !pointed(pixelModel + 0xC, psC) || !pointed(pixelModel + 0x14, ps14) || !pointed(pixelModel + 0x18, ps18))
            return Guard::Extent;
    }
    const bool linkage = ps ? (vs14 ^ ps14) & 0x7FFFF : vs14 & 0x1F;
    if (linkage == toggle || !decl || (vsFlags & kIndexedBufferVertexNoPatch) || (linkage && !ps))
        return Guard::Route;
    const auto stampAddress = vs + kIndexedBufferFetchCacheOffset + (alternate ? kIndexedBufferFetchCacheStride : 0) + 24;
    if (!linkage)
    {
        if (!span(stampAddress - 24, 28) || !span(std::uint64_t{ decl } + kIndexedBufferDeclMaskOffset, 20) || !root.writable(root.base, static_cast<std::uint32_t>(stampAddress), 4))
            return Guard::Extent;
        switch (CheckVertexFetchPatch(RootWords(root), g, vsWord, psWord, modes, std::nullopt))
        {
            case IndexedBufferDirtyState::Holds:
                break;
            case IndexedBufferDirtyState::VertexFetch:
                return Guard::Miss;
            default:
                return Guard::Extent;
        }
    }
    if (!pointed(std::uint64_t{ g } + 0x34C0, bound))
        return Guard::Extent;
    if (!bound && ((vsFlags | psFlags) & 0x10))
        return Guard::Import;
    if (!(modes & 0x800) && (ps8 & 0x70000000) > 0x10000000)
        return Guard::Sticky;
    if (!root.writable(root.base, g + 0x2920, 12) || !root.writable(root.base, g + kIndexedBufferModeControlOffset, 4) || !root.writable(root.base, g + kIndexedBufferStrideByteOffset, 16) ||
        !root.writable(root.base, g + kIndexedBufferModeWord, 4))
        return Guard::Extent;
    // Last guard, so no other refusal or read changes: a toggle is refused when the flush is already pending at entry or
    // the soft limit cannot be read.
    if (!linkage)
    {
        std::uint32_t soft = 0;
        if (!read(g + 0x38, soft) || RingFlushPending(cursor, soft))
            return Guard::Ring;
    }
    replay = { ps && (dirtyLow & kIndexedBufferDirtyPixel) ? std::optional{ ps18 } : std::nullopt,
               toggle ? std::optional{ (control & ~7U) | (ps ? 4U : 5U) } : std::nullopt,
               linkage ? std::optional{ modes | kIndexedBufferFetchCommandBuffer } : std::nullopt,
               (std::uint64_t{ stream[0] } << 32) | stream[1],
               (std::uint64_t{ stream[2] } << 32) | stream[3],
               vsC | psC,
               (linkage ? LinkageFrameWord(vs8, vs14, ps14) : vs8) | ps8,
               static_cast<std::uint32_t>(stampAddress),
               stamp };
    return std::nullopt;
}

// A replay store landing in the device shadow runs as a write scope of the owned state copy and reads
// that word back after it succeeded. `owned` is the option flag, read once by the replay.
bool StoreOwned(bool owned, const NativeDrawRootView& root, std::uint32_t g, OwnedSite site, std::uint32_t address, std::uint32_t value) noexcept
{
    return OwnedStoreWord(owned, g, address, site, [&]
                          {
                              return root.write(root.base, address, value);
                          });
}

void ReplayModeFold(const NativeDrawRootView& root, std::uint32_t g, const ModeFoldReplay& replay) noexcept
{
    const bool owned       = OwnedStateEnabled();
    const auto cacheStream = [&](std::uint32_t offset, std::uint64_t value)
    {
        StoreOwned(owned, root, g, OwnedSite::ReplayModeFold, g + kIndexedBufferStrideByteOffset + offset, static_cast<std::uint32_t>(value >> 32));
        StoreOwned(owned, root, g, OwnedSite::ReplayModeFold, g + kIndexedBufferStrideByteOffset + offset + 4, static_cast<std::uint32_t>(value));
    };
    if (replay.shadow28)
        StoreOwned(owned, root, g, OwnedSite::ReplayModeFold, g + 0x2928, *replay.shadow28);
    if (replay.control)
        StoreOwned(owned, root, g, OwnedSite::ReplayModeFold, g + kIndexedBufferModeControlOffset, *replay.control);
    if (replay.inlineModes)
    {
        StoreOwned(owned, root, g, OwnedSite::ReplayModeFold, g + kIndexedBufferModeWord, *replay.inlineModes);
        cacheStream(8, replay.second);
        cacheStream(0, replay.first);
    }
    else
    {
        cacheStream(0, replay.first);
        cacheStream(8, replay.second);
    }
    StoreOwned(owned, root, g, OwnedSite::ReplayModeFold, g + 0x2924, replay.shadow24);
    StoreOwned(owned, root, g, OwnedSite::ReplayModeFold, g + 0x2920, replay.shadow20);
    if (!replay.inlineModes)
        StoreOwned(owned, root, g, OwnedSite::ReplayModeFold, replay.stampAddress, replay.stamp);
}

// The stores of 0x826ADD88 that no fold or fetch miss replay covers, for a dirty IndexedBuffer root whose
// dirty guards held (.127.cpp:13127-14338, 0x826AC6C8 at .101.cpp:12733), planned only with the prepass cvar
// on. The dirty vertex fetch derive leaves the record, key cache and stamp unstored by design: a stamp without the record would make every later draw of the key busy.
std::optional<DirtyStoreGuard> PlanDirtyStores(const NativeDrawRootView& root, const StackReach& reach, std::uint32_t g, std::uint32_t dirty, bool covered, bool vertexFetch, bool tiledRecord, DirtyStoreReplay& replay) noexcept
{
    using Guard     = DirtyStoreGuard;
    replay          = {};
    const auto read = [&root](std::uint32_t address, std::uint32_t& value)
    {
        return root.Read(address, value);
    };
    std::uint32_t modes = 0, vsWord = 0, psWord = 0, decl = 0, cursor = 0, limit = 0;
    if (!root.write || !root.writable || !read(g + kIndexedBufferModeWord, modes) || !read(g + kIndexedBufferVertexShaderOffset, vsWord) || !read(g + kIndexedBufferPixelShaderOffset, psWord) ||
        !read(g + kIndexedBufferVertexDeclOffset, decl) || !read(g + kIndexedBufferCursorOffset, cursor) || !read(g + 0x34, limit))
        return Guard::Extent;

    struct DeviceStore
    {
        std::uint32_t offset, bytes;
    };

    constexpr std::array<DeviceStore, 9> kStoredByUpdate{ { { 0, 0x28 }, { 0x30, 4 }, { 0x2884, 4 }, { 0x2920, 12 }, { 0x2940, 4 }, { 0x2954, 4 }, { 0x2ABC, 4 }, { 0x2E38, 16 }, { 0x319C, 4 } } };
    const auto                           storedByUpdate = [&](std::uint64_t first, std::uint64_t bytes)
    {
        for (const auto& range : kStoredByUpdate)
            if (first < std::uint64_t{ g } + range.offset + range.bytes && std::uint64_t{ g } + range.offset < first + bytes)
                return true;
        return false;
    };

    struct Region
    {
        std::uint64_t key, bytes;
    };

    std::array<Region, 4> regions{};
    std::size_t           regionCount = 0;
    const auto            addRegion   = [&](std::uint64_t address, std::uint64_t bytes)
    {
        if (!bytes)
            return true;
        const auto key = address < (std::uint64_t{ 1 } << 32) ? GuestSpanKey(static_cast<std::uint32_t>(address), bytes) : std::nullopt;
        if (!key)
            return false;
        regions[regionCount++] = { *key, bytes };
        return true;
    };
    constexpr std::uint32_t kDeviceBytes = 0x34CC;
    if (!addRegion(g, kDeviceBytes))
        return Guard::Extent;
    // HIZ writes eight bytes after the cursor, so the region reaches at least that far whatever the hard
    // limit says.
    if (!addRegion(cursor, std::max<std::uint64_t>(limit > cursor ? std::uint64_t{ limit } - cursor : 0, 12)))
        return Guard::Extent;
    if (tiledRecord)
    {
        std::uint32_t tileCursor = 0;
        if (!read(g + kTileListCursorOffset, tileCursor) || !addRegion(tileCursor, 16))
            return Guard::Extent;
    }
    if (!addRegion(reach.Low(), reach.High() - reach.Low()))
        return Guard::Extent;
    for (std::size_t i = 0; i < regionCount; ++i)
        for (std::size_t j = i + 1; j < regionCount; ++j)
            if (GuestKeysOverlap(regions[i].key, regions[i].bytes, regions[j].key, regions[j].bytes))
                return Guard::Extent;
    const auto blocked = [&](std::uint64_t address, std::uint64_t bytes, bool inDevice)
    {
        if (!bytes)
            return false;
        const auto key = address + bytes <= (std::uint64_t{ 1 } << 32) ? GuestSpanKey(static_cast<std::uint32_t>(address), bytes) : std::nullopt;
        if (!key || reach.Overlaps(address, bytes))
            return true;
        for (std::size_t i = inDevice ? 1 : 0; i < regionCount; ++i)
            if (GuestKeysOverlap(*key, bytes, regions[i].key, regions[i].bytes))
                return true;
        return false;
    };
    const auto pointed = [&](std::uint64_t address, std::uint32_t& value, bool inDevice = false)
    {
        return address <= UINT32_MAX - 3 && !(address & 3) && !blocked(address, 4, inDevice) && !(inDevice && storedByUpdate(address, 4)) && read(static_cast<std::uint32_t>(address), value);
    };
    const auto meets = [](std::uint64_t a, std::uint64_t alen, std::uint64_t b, std::uint64_t blen)
    {
        const auto ka = a < (std::uint64_t{ 1 } << 32) ? GuestSpanKey(static_cast<std::uint32_t>(a), alen) : std::nullopt;
        const auto kb = b < (std::uint64_t{ 1 } << 32) ? GuestSpanKey(static_cast<std::uint32_t>(b), blen) : std::nullopt;
        return !ka || !kb || GuestKeysOverlap(*ka, alen, *kb, blen);
    };
    const std::uint64_t     vs = vsWord, ps = psWord;
    constexpr std::uint64_t kVsWindow = 0x38C, kPsWindow = 0x44, kDeclWindow = 20;
    const bool              usesPs = ps && (vs || (dirty & 0x20000));
    if (vs && (blocked(vs, kVsWindow, false) || (usesPs && meets(vs, kVsWindow, ps, kPsWindow)) || (decl && (blocked(decl + std::uint64_t{ kIndexedBufferDeclMaskOffset }, kDeclWindow, false) || meets(vs, kVsWindow, decl + std::uint64_t{ kIndexedBufferDeclMaskOffset }, kDeclWindow)))))
        return Guard::Extent;
    if (usesPs && blocked(ps, kPsWindow, false))
        return Guard::Extent;
    std::uint32_t       flags = 0, psFlags = 0, psOffset = 0, ps8 = 0, psC = 0, ps18 = 0, bound = 0;
    const std::uint64_t flagsAddress = vs + kIndexedBufferVertexFlagsOffset;
    if (vs && !pointed(flagsAddress, flags))
        return Guard::Extent;
    std::uint64_t pixelModel = 0;
    if (usesPs)
    {
        if (!pointed(ps + 0x40, psOffset) || !pointed(ps + 0x28, psFlags))
            return Guard::Extent;
        pixelModel = ps + psOffset + 0x28;
        if (!pointed(pixelModel + 8, ps8) || !pointed(pixelModel + 0xC, psC) || !pointed(pixelModel + 0x18, ps18) || (vs && meets(vs, kVsWindow, pixelModel + 8, 0x14)))
            return Guard::Extent;
    }
    if (vs && !covered)
    {
        if (!pointed(std::uint64_t{ g } + 0x34C0, bound, true))
            return Guard::Extent;
        if (!bound && ((flags | psFlags) & 0x10))
            return Guard::BugCheck;
    }
    if (dirty & 0x20000)
    {
        std::uint32_t a = 0, o = 0, e4c = 0, c0 = 0, c8 = 0;
        if (!read(g + 0x2934, a) || !read(g + 0x2940, o) || !read(g + 0x2E4C, e4c) || !pointed(std::uint64_t{ g } + 0x34C0, c0, true) || !pointed(std::uint64_t{ g } + 0x34C8, c8, true))
            return Guard::Extent;
        const auto          hiz  = ComputeHizScalars(modes, a, o, e4c, ps8);
        const std::uint32_t k    = (modes >> 16) & 0xFF;
        const bool          emit = hiz.u && (k & 4) && (!c0 || c8 == 1);
        if (covered)
        {
            // A fold writes G+0x2ABC itself, so reject conflicting byte updates.
            if (emit)
                return Guard::HizEmit;
            if (hiz.z && !(k & 4))
                return Guard::HizPending;
        }
        else
        {
            // 0x826AC6C8 stores the byte G+0x2ABD & 0xFB, then wraps the ring when the cursor is above the soft limit (refused),
            // then writes two ring words at cursor + 4 and + 8 (omitted, as for every consumed dirty root).
            if (emit)
            {
                std::uint32_t soft = 0;
                if (!read(g + kIndexedBufferSoftLimitOffset, soft))
                    return Guard::Extent;
                if (RingFlushPending(cursor, soft))
                    return Guard::Ring;
                // The omitted ring words must not land on the index object a later draw reads: its header would differ.
                std::uint32_t indexObject = 0;
                const auto    words       = GuestSpanKey(cursor + 4, 8);
                const auto    object      = read(g + kIndexedBufferStatePointerOffset, indexObject) ? GuestSpanKey(indexObject, 32) : std::nullopt;
                if (!words || !object || GuestKeysOverlap(*words, 8, *object, 32))
                    return Guard::Extent;
                replay.modesClear |= 0x00040000;
                replay.modelled |= kDirtyModelledHizEmit;
            }
            // The set arm stores G+0x2ABD | 4 whether or not the bit is set.
            if (hiz.z)
            {
                replay.modesSet |= 0x00040000;
                if (!(k & 4))
                    replay.modelled |= kDirtyModelledHizPending;
            }
            if (emit || hiz.z)
            {
                if (!root.writable(root.base, g + kIndexedBufferModeWord, 4))
                    return Guard::Extent;
                replay.modesWord = true;
            }
        }
        if (!root.writable(root.base, g + 0x2940, 4))
            return Guard::Extent;
        replay.hiz = hiz.stored;
    }
    if (!vs)
        return std::nullopt;
    if (ps)
    {
        const bool high = (ps8 & 0x70000000) > 0x10000000;
        if (covered)
        {
            if (!(modes & 0x800) && high)
                return Guard::Sticky;
        }
        else
        {
            // 0x826ADEA4 stores the byte G+0x2ABE | (high ? 8 : 0) whenever there is a PS; no call, no ring word.
            if (!root.writable(root.base, g + kIndexedBufferModeWord, 4))
                return Guard::Extent;
            replay.modesWord = true;
            if (high)
            {
                replay.modesSet |= 0x800;
                if (!(modes & 0x800))
                    replay.modelled |= kDirtyModelledSticky;
            }
        }
    }
    if (!covered && !(dirty & (kIndexedBufferStrideDirty | kIndexedBufferDirtyPixel)))
        return std::nullopt;
    const bool    alternate = !ps && (flags & kIndexedBufferVertexAlternate);
    std::uint32_t vsOffset = 0, vs8 = 0, vsC = 0, vs14 = 0, ps14 = 0;
    if (!pointed(vs + 0x380 + (alternate ? 8 : 0), vsOffset))
        return Guard::Extent;
    const auto model = vs + vsOffset + 0x368;
    if (!pointed(model + 8, vs8) || !pointed(model + 0xC, vsC) || !pointed(model + 0x14, vs14))
        return Guard::Extent;
    if (meets(model + 8, 0x10, vs + kIndexedBufferFetchCacheOffset, 28) || meets(model + 8, 0x10, vs + kIndexedBufferFetchCacheOffset + kIndexedBufferFetchCacheStride, 28))
        return Guard::Extent;
    if (ps && !pointed(pixelModel + 0x14, ps14))
        return Guard::Extent;
    if (covered)
        return std::nullopt;
    const bool linkage = ps ? (vs14 ^ ps14) & 0x7FFFF : vs14 & 0x1F;
    // The inline copy of 0x826ADA38 stores other words, which are not modelled: the G+0x2ABE bit 0x80 and linkage routes (for
    // either dirty bit), and G+0x2ABC bit 0x80 with the stride bit and a patchable VS.
    if ((modes & kIndexedBufferFetchCommandBuffer) || linkage || ((dirty & kIndexedBufferStrideDirty) && decl && !(flags & kIndexedBufferVertexNoPatch) && (modes & kIndexedBufferFetchNoPatch)))
        return Guard::InlineCopy;
    const auto stampAddress = vs + kIndexedBufferFetchCacheOffset + (alternate ? kIndexedBufferFetchCacheStride : 0) + 24;
    if (!root.writable(root.base, g + 0x2920, 12))
        return Guard::Extent;
    replay.shadow24 = vsC | psC;
    replay.shadow20 = vs8 | ps8;
    if (ps && (dirty & kIndexedBufferDirtyPixel))
    {
        if (!root.writable(root.base, g + 0x2928, 4))
            return Guard::Extent;
        replay.shadow28 = ps18;
    }
    if (!(dirty & kIndexedBufferStrideDirty))
        return std::nullopt;
    std::uint32_t stamp = 0, fence = 0;
    if (vertexFetch)
    {
        // A miss whose record is still in flight makes 0x826ADC48 return 0, and the Original copies the VS inline instead.
        std::uint32_t issued = 0, progress = 0, retired = 0;
        if (!pointed(stampAddress, stamp) || !read(g + 0x2A9C, issued) || !read(g + 0x2A90, progress))
            return Guard::Extent;
        if (stamp)
        {
            if (!pointed(progress, retired))
                return Guard::Extent;
            if (issued - stamp < issued - retired)
                return Guard::InlineCopy;
        }
    }
    else
    {
        std::uint32_t soft = 0;
        if (!read(g + kIndexedBufferSoftLimitOffset, soft))
            return Guard::Extent;
        if (RingFlushPending(cursor, soft))
            return Guard::Ring;
        if (!pointed(stampAddress, stamp) || !read(g + 0x2A9C, fence) || !root.writable(root.base, static_cast<std::uint32_t>(stampAddress), 4))
            return Guard::Extent;
        replay.stampAddress = static_cast<std::uint32_t>(stampAddress);
        replay.stamp        = fence;
    }
    // A hit stores the key cache from the stream words. A miss leaves it as it is, as the dirty vertex fetch consume does: the
    // Original stores it only with the patch and the record, and a cached key without them would make a later draw skip its patch.
    if (decl && !(flags & kIndexedBufferVertexNoPatch) && !vertexFetch)
    {
        std::uint32_t stream[4]{};
        for (std::uint32_t i = 0; i < 4; ++i)
            if (!read(g + kIndexedBufferStreamOffset + i * 4, stream[i]))
                return Guard::Extent;
        if (!root.writable(root.base, g + kIndexedBufferStrideByteOffset, 16))
            return Guard::Extent;
        replay.first  = (std::uint64_t{ stream[0] } << 32) | stream[1];
        replay.second = (std::uint64_t{ stream[2] } << 32) | stream[3];
    }
    return std::nullopt;
}

bool ReplayDirtyStores(const NativeDrawRootView& root, std::uint32_t g, const DirtyStoreReplay& replay) noexcept
{
    const bool owned = OwnedStateEnabled();
    bool       ok    = true;
    const auto store = [&](std::uint32_t address, std::uint32_t value)
    {
        ok = StoreOwned(owned, root, g, OwnedSite::ReplayDirtyStores, address, value) && ok;
    };
    const auto cacheStream = [&](std::uint32_t offset, std::uint64_t value)
    {
        store(g + kIndexedBufferStrideByteOffset + offset, static_cast<std::uint32_t>(value >> 32));
        store(g + kIndexedBufferStrideByteOffset + offset + 4, static_cast<std::uint32_t>(value));
    };
    if (replay.hiz)
        store(g + 0x2940, *replay.hiz);
    if (replay.modesWord)
    {
        std::uint32_t word = 0;
        if (root.Read(g + kIndexedBufferModeWord, word))
            store(g + kIndexedBufferModeWord, (word & ~replay.modesClear) | replay.modesSet);
        else
            ok = false;
    }
    if (replay.shadow28)
        store(g + 0x2928, *replay.shadow28);
    if (replay.first && replay.second)
    {
        cacheStream(0, *replay.first);
        cacheStream(8, *replay.second);
    }
    if (replay.shadow24 && replay.shadow20)
    {
        store(g + 0x2924, *replay.shadow24);
        store(g + 0x2920, *replay.shadow20);
    }
    if (replay.stampAddress)
        store(replay.stampAddress, replay.stamp);
    return ok;
}

// One word range the fetch miss path touches. Ranges of one nonzero owner are one object the path reads and then writes.
struct GuestRange
{
    std::uint64_t first = 0, size = 0;
    int           owner = 0;
};

bool Meets(const GuestRange& a, const GuestRange& b) noexcept
{
    return a.size && b.size && a.first < b.first + b.size && b.first < a.first + a.size;
}

// A primary reusable miss in 0x826ADD88 (.127.cpp:13127): 0x826ADB98 (ring packets only, .70.cpp:13287), then
// 0x826ADC48 (.50.cpp:12922) patches through 0x826AD150 and stores the record and key cache (:13078-13101);
// 0x826AE538 stores the stamp (:14266-14337), the fence G+0x2A9C read at replay. `dry` only reads.
std::optional<FetchMissRefusal> PlanFetchMiss(const NativeDrawRootView& root, const StackReach& reach, std::uint32_t entrySp, std::uint32_t g, std::uint32_t dirtyLow, FetchMissReplay& replay, bool dry = false) noexcept
{
    using Refusal = FetchMissRefusal;
    if (!dry && (dirtyLow & kIndexedBufferDirtyLowMask) != kIndexedBufferStrideDirty)
        return Refusal::Dirty;
    if (!root.read || !root.write || !root.writable)
        return Refusal::Extent;
    constexpr std::uint64_t kEnd = std::uint64_t{ 1 } << 32;
    // The entry function (208 bytes), 0x826ADD88 (256) and 0x826ADC48 (128) lie between the entry r1 and the patch routine's.
    constexpr std::uint32_t kPatchSp = 208 + 256 + 128, kPatchReach = kPatchSp + 592 + 8;
    constexpr std::uint32_t kRecord = 40, kStampAt = 64, kListRel = 892, kVariantRel = 896;
    constexpr std::uint32_t kMaxPackets = 1024, kBound = 0x34C0;
    constexpr std::uint64_t kDeviceEnd = kBound + 4;
    static_assert(kDeviceEnd >= kIndexedBufferDeviceSpan);
    try
    {
        const auto word = [&root](std::uint64_t address, std::uint32_t& value)
        {
            return !(address & 3) && address <= UINT32_MAX - 3 && root.Read(static_cast<std::uint32_t>(address), value);
        };
        const std::uint64_t graphics = g;
        std::uint32_t       modes = 0, vsWord = 0, psWord = 0, decl = 0, issued = 0, progress = 0, cursor = 0, soft = 0, bound = 0;
        if (!word(graphics + kIndexedBufferModeWord, modes) || !word(graphics + kIndexedBufferVertexShaderOffset, vsWord) || !word(graphics + kIndexedBufferPixelShaderOffset, psWord) ||
            !word(graphics + kIndexedBufferVertexDeclOffset, decl) || !word(graphics + 0x2A9C, issued) || !word(graphics + 0x2A90, progress) || !word(graphics + 0x30, cursor) ||
            !word(graphics + 0x38, soft) || !word(graphics + kBound, bound))
            return Refusal::Extent;
        if (modes & kIndexedBufferZPrepass)
            return Refusal::ZPrepass;
        const std::uint64_t vs = vsWord, ps = psWord;
        if (!vs || !decl)
            return Refusal::Extent;
        std::uint32_t flags = 0, listRel = 0, vsRel = 0;
        if (!word(vs + kIndexedBufferVertexFlagsOffset, flags) || !word(vs + kListRel, listRel) || !word(vs + kVariantRel, vsRel))
            return Refusal::Extent;
        if (!ps && (flags & kIndexedBufferVertexAlternate))
            return Refusal::Variant;
        const std::uint64_t metadataAt = vs + vsRel + kIndexedBufferVertexFlagsOffset;
        std::uint32_t       psFlags = 0, psOffset = 0, ps8 = 0, psC = 0, ps14 = 0;
        std::uint64_t       pixelModel = 0;
        if (ps)
        {
            if (!word(ps + 0x28, psFlags) || !word(ps + 0x40, psOffset))
                return Refusal::Extent;
            pixelModel = ps + psOffset + 0x28;
            if (!word(pixelModel + 8, ps8) || !word(pixelModel + 0xC, psC) || !word(pixelModel + 0x14, ps14))
                return Refusal::Extent;
        }
        std::uint32_t id = 0, stamp = 0, retired = 0;
        if (!word(std::uint64_t{ decl } + kIndexedBufferDeclTagOffset, id) || !word(vs + kRecord + 24, stamp))
            return Refusal::Extent;
        // 0x826ADB98 stops at the first list entry with a zero count and reads each earlier entry's head and the word after it
        // (.70.cpp:13330); both must be readable.
        std::uint32_t packets  = 0;
        std::uint64_t listBase = 0, listStart = 0;
        if (listRel)
        {
            std::uint32_t span = 0;
            listBase           = vs + kIndexedBufferVertexFlagsOffset + listRel;
            listStart          = listBase + 20;
            if (!word(listBase + 16, span))
                return Refusal::Extent;
            const std::uint64_t listEnd = listStart + span;
            if (listEnd >= kEnd)
                return Refusal::Extent;
            for (std::uint64_t entry = listStart; entry < listEnd; entry += 8)
            {
                std::uint32_t head = 0, payload = 0;
                if (!word(entry, head))
                    return Refusal::Extent;
                if (!(head & 0xFFFF))
                    break;
                if (!word(entry + 4, payload))
                    return Refusal::Extent;
                if (++packets > kMaxPackets)
                    return Refusal::Extent;
            }
        }
        // Original calls the wrap routine 0x8269C588 before its first ring word, and it may move G+0x2A9C.
        if (RingFlushPending(cursor, soft))
            return Refusal::Ring;
        if (entrySp < kPatchReach || entrySp - kPatchReach < reach.Low())
            return Refusal::Stack;

        const GuestMemoryRead read = [&word](std::uint64_t address, std::uint64_t bytes, bool physical) -> GuestBytes
        {
            if (physical || !bytes || bytes > 4096 || address + bytes > kEnd)
                return {};
            const std::uint64_t       first = address & ~std::uint64_t{ 3 }, last = (address + bytes + 3) & ~std::uint64_t{ 3 };
            std::vector<std::uint8_t> raw;
            raw.reserve(static_cast<std::size_t>(last - first));
            for (std::uint64_t at = first; at < last; at += 4)
            {
                std::uint32_t value = 0;
                if (!word(at, value))
                    return {};
                raw.insert(raw.end(), { static_cast<std::uint8_t>(value >> 24), static_cast<std::uint8_t>(value >> 16), static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value) });
            }
            const auto begin = raw.begin() + static_cast<std::ptrdiff_t>(address - first);
            return GuestBytes(std::vector<std::uint8_t>(begin, begin + static_cast<std::ptrdiff_t>(bytes)));
        };
        VertexFetchReplaySource source;
        std::string             error;
        if (!ReadVertexFetchReplayInputs(read, { vsWord, 0, decl, g + kIndexedBufferStreamOffset, entrySp - kPatchSp }, source, error))
            return Refusal::Plan;
        // The keys and the shader words come from the planner's own snapshot: the patch bytes and the stored keys are one read.
        const bool sameMetadata = std::any_of(source.reads.begin(), source.reads.end(), [&](const auto& range)
                                              {
                                                  return range.first == metadataAt && range.size == 32;
                                              });
        if (source.metadata.size() != 32 || source.inputs.streamStrides.size() != 16 || !sameMetadata)
            return Refusal::Plan;
        const auto be32 = [](const std::vector<std::uint8_t>& bytes, std::size_t at)
        {
            return (std::uint32_t{ bytes[at] } << 24) | (std::uint32_t{ bytes[at + 1] } << 16) | (std::uint32_t{ bytes[at + 2] } << 8) | bytes[at + 3];
        };
        std::uint32_t meta[8]{}, key[4]{};
        for (std::size_t i = 0; i < 8; ++i)
            meta[i] = be32(source.metadata, i * 4);
        for (std::size_t i = 0; i < 4; ++i)
            key[i] = be32(source.inputs.streamStrides, i * 4);
        if (ps ? ((meta[5] ^ ps14) & 0x7FFFF) != 0 : (meta[5] & 0x1F) != 0)
            return Refusal::Inline;
        if (!bound && ((flags | psFlags) & 0x10))
            return Refusal::Import;
        if (ps && !(modes & 0x800) && (ps8 & 0x70000000) > 0x10000000)
            return Refusal::Sticky;
        if (!id)
            return Refusal::FreshId;
        if (stamp)
        {
            if (!word(progress, retired))
                return Refusal::Extent;
            if (issued - stamp < issued - retired)
                return Refusal::Busy;
        }
        const auto plan = PlanVertexFetchReplay(source.inputs);
        if (!plan.ok)
            return Refusal::Plan;
        if (source.codeAddress & 3)
            return Refusal::Extent;

        constexpr int           kRecordOwner = 1;
        const std::uint64_t     codeAddress  = source.codeAddress;
        const GuestRange        device{ graphics, kDeviceEnd };
        std::vector<GuestRange> reads{ { vs + kIndexedBufferVertexFlagsOffset, 4 },
                                       { vs + kListRel, 4 },
                                       { vs + kRecord, 28, kRecordOwner },
                                       { decl + 24ULL, 28 + 12ULL * (source.inputs.declaration.size() / 12) },
                                       { progress, 4 } };
        for (const auto& range : source.reads)
            if (!(range.first == graphics + kIndexedBufferStreamOffset && range.size == 16))
                reads.push_back({ range.first, range.size });
        if (listRel)
        {
            reads.push_back({ listBase + 16, 4 });
            reads.push_back({ listStart, 8 * (std::uint64_t{ packets } + 1) });
        }
        if (ps)
        {
            reads.push_back({ ps + 0x28, 4 });
            reads.push_back({ ps + 0x40, 4 });
            reads.push_back({ pixelModel + 8, 16 });
        }
        std::vector<GuestRange> writes{ { codeAddress, source.inputs.codeSlots * 12ULL }, { vs + kRecord, 28, kRecordOwner } };
        // Guest physical memory is visible through the 0xA..., 0xC... and 0xE... views, and nothing here maps one view onto
        // another: ranges are compared by address, so ranges in those views must all share one view.
        {
            std::vector<std::uint64_t> ends;
            for (const auto* ranges : { &reads, &writes })
                for (const auto& range : *ranges)
                    if (range.size)
                    {
                        ends.push_back(range.first);
                        ends.push_back(range.first + range.size - 1);
                    }
            ends.push_back(graphics);
            ends.push_back(entrySp - kPatchReach);
            ends.push_back(entrySp - 1);
            if (GuestAddressesMixViews(ends))
                return Refusal::Alias;
        }
        const GuestRange frame{ entrySp - kPatchReach, kPatchReach };
        for (const auto* ranges : { &reads, &writes })
            for (const auto& range : *ranges)
                if (range.first + range.size > kEnd || reach.Overlaps(range.first, range.size) || Meets(range, device) || Meets(range, frame))
                    return Refusal::Alias;
        if (Meets(device, frame))
            return Refusal::Alias;
        for (std::size_t i = 0; i < writes.size(); ++i)
        {
            for (const auto& range : reads)
                if ((!range.owner || range.owner != writes[i].owner) && Meets(writes[i], range))
                    return Refusal::Alias;
            for (std::size_t j = i + 1; j < writes.size(); ++j)
                if (Meets(writes[i], writes[j]))
                    return Refusal::Alias;
        }

        auto& stores = replay.stores;
        for (const auto& write : plan.writes)
            for (std::uint32_t lane = 0; lane < 3; ++lane)
                stores.emplace_back(static_cast<std::uint32_t>(codeAddress + write.slot * 12ULL + lane * 4), write.words[lane]);
        const auto at = [](std::uint64_t address)
        {
            return static_cast<std::uint32_t>(address);
        };
        stores.emplace_back(at(vs + kRecord), id);
        for (std::uint32_t i = 0; i < 4; ++i)
            stores.emplace_back(at(vs + kRecord + 8 + i * 4), key[i]);
        for (std::uint32_t i = 0; i < 4; ++i)
            stores.emplace_back(at(graphics + kIndexedBufferStrideByteOffset + i * 4), key[i]);
        stores.emplace_back(at(graphics + 0x2924), meta[3] | psC);
        stores.emplace_back(at(graphics + 0x2920), meta[2] | ps8);
        // The stamp is the fence read again at the replay, right before its store.
        replay.fenceAddress = at(graphics + 0x2A9C);
        replay.stampAddress = at(vs + kStampAt);
        if (!root.writable(root.base, replay.stampAddress, 4))
            return Refusal::Extent;
        for (const auto& [address, value] : stores)
            if (!root.writable(root.base, address, 4))
                return Refusal::Extent;
        return std::nullopt;
    }
    catch (...)
    {
        return Refusal::Extent;
    }
}

#if REREVVED_DEVELOPER
std::size_t DirtySetKey(std::uint32_t dirtyLow) noexcept
{
    return (dirtyLow & kIndexedBufferDirtyLowMask) >> 17;
}

std::size_t ClassifyFetchMissHiz(const NativeDrawRootView& root, std::uint32_t g) noexcept
{
    constexpr auto kUnknown = static_cast<std::size_t>(4);
    if (!root.read)
        return kUnknown;
    const auto word = [&](std::uint64_t address, std::uint32_t& value)
    {
        return !(address & 3) && address <= UINT32_MAX - 3 && root.Read(static_cast<std::uint32_t>(address), value);
    };
    const std::uint64_t graphics = g;
    std::uint32_t       modes = 0, a = 0, o = 0, e4c = 0, bound = 0, boundAlt = 0, psWord = 0, ps8 = 0;
    if (!word(graphics + kIndexedBufferModeWord, modes) || !word(graphics + 0x2934, a) || !word(graphics + 0x2940, o) || !word(graphics + 0x2E4C, e4c) || !word(graphics + 0x34C0, bound) ||
        !word(graphics + 0x34C8, boundAlt) || !word(graphics + kIndexedBufferPixelShaderOffset, psWord))
        return kUnknown;
    if (psWord)
    {
        std::uint32_t psOffset = 0;
        if (!word(std::uint64_t{ psWord } + 0x40, psOffset) || !word(std::uint64_t{ psWord } + psOffset + 0x28 + 8, ps8))
            return kUnknown;
    }
    const auto          hiz  = ComputeHizScalars(modes, a, o, e4c, ps8);
    const std::uint32_t x    = (o & ~1U) | hiz.b;
    const bool          emit = hiz.u && ((modes >> 16) & 4) && (!bound || boundAlt == 1);
    if (emit)
        return 0;
    if (hiz.z)
        return 1;
    if (x != o && x != hiz.stored)
        return 2;
    return 3;
}

void NoteFetchMissDiagnostics(const NativeDrawRootView& root, const StackReach& reach, std::uint32_t entrySp, std::uint32_t g, std::uint32_t dirtyLow, std::optional<FetchMissRefusal> refused) noexcept
{
    const auto set = DirtySetKey(dirtyLow);
    LeanAdd(fetchMissDirtySetCounts[set], 1);
    if (refused == FetchMissRefusal::Dirty)
    {
        FetchMissReplay scratch;
        std::size_t     reason = 7;
        const auto      next   = PlanFetchMiss(root, reach, entrySp, g, dirtyLow, scratch, true);
        if (!next)
            reason = (dirtyLow & 0x20000) ? 4 : 0;
        else
            switch (*next)
            {
                case FetchMissRefusal::FreshId:
                    reason = 1;
                    break;
                case FetchMissRefusal::Inline:
                    reason = 2;
                    break;
                case FetchMissRefusal::Busy:
                    reason = 3;
                    break;
                case FetchMissRefusal::Alias:
                    reason = 5;
                    break;
                case FetchMissRefusal::Extent:
                    reason = 6;
                    break;
                default:
                    break;
            }
        LeanAdd(fetchMissNextCounts[reason], 1);
    }
    if (dirtyLow & 0x20000)
        LeanAdd(fetchMissHizCounts[ClassifyFetchMissHiz(root, g)], 1);
}
#endif

bool ReplayFetchMiss(const NativeDrawRootView& root, std::uint32_t g, const FetchMissReplay& replay) noexcept
{
    // The replay stores patch words into the guest VS: the census files it before they land.
    NoteDrainCensusEvent(DrainCensusClass::PatchReplay);
    const bool owned = OwnedStateEnabled();
    bool       ok    = true;
    for (const auto& [address, value] : replay.stores)
        ok = StoreOwned(owned, root, g, OwnedSite::ReplayFetchMiss, address, value) && ok;
    std::uint32_t fence = 0;
    return ok && root.Read(replay.fenceAddress, fence) && StoreOwned(owned, root, g, OwnedSite::ReplayFetchMiss, replay.stampAddress, fence);
}

} // namespace

bool GuestAddressesMixViews(std::span<const std::uint64_t> addresses) noexcept
{
    // Only 0xA0000000 and up are views of the one physical heap (rerevved-sdk src/system/xmemory.cpp:241-246); the virtual
    // heaps below have their own backing, so only the ordinary address overlap test applies to them.
    std::optional<std::uint64_t> mirror;
    for (const auto address : addresses)
        if (address >= 0xA0000000ULL && address < (std::uint64_t{ 1 } << 32))
        {
            if (mirror && *mirror != address >> 29)
                return true;
            mirror = address >> 29;
        }
    return false;
}

namespace
{

IndexedBufferDirtyState CheckDirtyState(const WordSource& read, std::uint32_t graphics, std::uint32_t dirtyLow, std::optional<std::uint8_t> stream0) noexcept
{
    constexpr std::uint32_t kHighest = kIndexedBufferVertexShaderOffset;
    static_assert(kHighest > kIndexedBufferPixelShaderOffset && kHighest > kIndexedBufferModeControlOffset && kHighest > kIndexedBufferModeWord);
    std::uint32_t modes = 0, vertex = 0;
    if (!read || !graphics || graphics > 0xFFFFFFFFU - (kHighest + 3) || !read(graphics + kIndexedBufferModeWord, modes))
        return IndexedBufferDirtyState::Unreadable;
    if (modes & kIndexedBufferRecordedShader)
        return IndexedBufferDirtyState::Recorded;
    if (!read(graphics + kIndexedBufferVertexShaderOffset, vertex))
        return IndexedBufferDirtyState::Unreadable;
    if (!vertex)
        return IndexedBufferDirtyState::Holds;
    std::uint32_t pixel = 0, control = 0;
    if (!read(graphics + kIndexedBufferPixelShaderOffset, pixel) || !read(graphics + kIndexedBufferModeControlOffset, control))
        return IndexedBufferDirtyState::Unreadable;
    const auto mode = control & 7;
    if (pixel ? (dirtyLow & kIndexedBufferDirtyPixel) && mode != 4 : mode != 5)
        return IndexedBufferDirtyState::ModeToggle;
    if (modes & kIndexedBufferZPrepass)
    {
        std::uint32_t flags = 0;
        if (vertex > 0xFFFFFFFFU - (kIndexedBufferVertexFlagsOffset + 3) || !read(vertex + kIndexedBufferVertexFlagsOffset, flags))
            return IndexedBufferDirtyState::Unreadable;
        if (flags & 0x20)
            return IndexedBufferDirtyState::ZPrepass;
    }
    if (dirtyLow & kIndexedBufferStrideDirty)
        return CheckVertexFetchPatch(read, graphics, vertex, pixel, modes, stream0);
    return IndexedBufferDirtyState::Holds;
}

} // namespace

IndexedBufferDirtyState CheckIndexedBufferDirtyState(IndexedBufferWordReader read, const std::uint8_t* base, std::uint32_t graphics, std::uint32_t dirtyLow, std::optional<std::uint8_t> stream0) noexcept
{
    return CheckDirtyState({ read, base, nullptr }, graphics, dirtyLow, stream0);
}

#if REREVVED_DEVELOPER
FetchRoute ClassifyFetchRoute(IndexedBufferWordReader reader, const std::uint8_t* base, std::uint32_t graphics, std::optional<std::uint8_t> stream0) noexcept
{
    const WordSource read{ reader, base, nullptr };
    const auto       word = [&](std::uint64_t address, std::uint32_t& out)
    {
        return address <= 0xFFFFFFFFULL - 3 && read(static_cast<std::uint32_t>(address), out);
    };
    const std::uint64_t g       = graphics;
    const auto          differs = FetchLinkageDiffers(read, graphics);
    std::uint32_t       modes = 0, vertex = 0, pixel = 0, decl = 0, flags = 0;
    if (!differs || !word(g + kIndexedBufferModeWord, modes) || !word(g + kIndexedBufferVertexShaderOffset, vertex) || !word(g + kIndexedBufferPixelShaderOffset, pixel) ||
        !word(g + kIndexedBufferVertexDeclOffset, decl) || !word(std::uint64_t{ vertex } + kIndexedBufferVertexFlagsOffset, flags))
        return FetchRoute::Unreadable;
    const bool alternate = !pixel && (flags & kIndexedBufferVertexAlternate);
    if (*differs)
        return FetchRoute::Linkage;
    if (modes & kIndexedBufferFetchCommandBuffer)
        return FetchRoute::Sticky;
    if (!decl || (flags & kIndexedBufferVertexNoPatch))
        return FetchRoute::NoPatch;
    switch (CheckVertexFetchPatch(read, graphics, vertex, pixel, modes, stream0))
    {
        case IndexedBufferDirtyState::Holds:
            return FetchRoute::Hit;
        case IndexedBufferDirtyState::VertexFetch:
            break;
        default:
            return FetchRoute::Unreadable;
    }
    // 0x826ADCB0..0x826ADCD8, then the ID test at 0x826ADD14.
    std::uint32_t stamp = 0, issued = 0, block = 0, retired = 0, id = 0;
    if (!word(std::uint64_t{ vertex } + kIndexedBufferFetchCacheOffset + (alternate ? kIndexedBufferFetchCacheStride : 0) + 24, stamp) ||
        !word(std::uint64_t{ decl } + kIndexedBufferDeclTagOffset, id))
        return FetchRoute::Unreadable;
    if (stamp)
    {
        if (!word(g + 0x2A9C, issued) || !word(g + 0x2A90, block) || !word(block, retired))
            return FetchRoute::Unreadable;
        if (issued - stamp < issued - retired)
            return FetchRoute::Busy;
    }
    return id ? FetchRoute::Reusable : FetchRoute::FreshId;
}

std::size_t ClassifyModeRow(IndexedBufferWordReader read, const std::uint8_t* base, std::uint32_t graphics) noexcept
{
    std::uint32_t modes = 0, pixel = 0;
    const auto    route = static_cast<std::size_t>(ClassifyFetchRoute(read, base, graphics, std::nullopt));
    if (!read(base, graphics + kIndexedBufferModeWord, modes) || !read(base, graphics + kIndexedBufferPixelShaderOffset, pixel))
        return static_cast<std::size_t>(FetchRoute::Unreadable);
    return ((pixel ? 2 : 0) + ((modes & 8) ? 1 : 0)) * kFetchRouteCount + route;
}
#endif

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
                                                         ConsumeShape&          shape) noexcept
{
    shape             = {};
    shape.prepassCvar = tiledCvar && folds.tiledPrepass;
    if (!scope.Observed())
        return IndexedBufferFallback::Dispatcher;
    if (!scope.Root())
        return IndexedBufferFallback::Nested;
    root = CurrentNativeDrawRoot();
    if (!root.read)
        return IndexedBufferFallback::Dispatcher;
    if (!RingStubsReady(graphics))
        return IndexedBufferFallback::Stubs;
    // Before any other guest word is read: a skipped Original's saves would change the words below. A device
    // whose block would wrap past 2^32 cannot be placed (its words are unreadable), as for the other consumes.
    if (graphics > 0xFFFFFFFFU - footprint.deviceSpan)
        return IndexedBufferFallback::Unreadable;
    StackReach reach;
    {
        const auto word = [&root](std::uint32_t address, std::uint32_t& value)
        {
            return root.Read(address, value);
        };
        if (StackReachRefuses(word, frame, footprint, graphics, reach) || IndexedBufferStackObjectsOverlap(word, reach, graphics) ||
            (objects.overlaps && objects.overlaps(reach, root, objects.context)))
            return IndexedBufferFallback::StackOverlap;
    }
    bool         tiledRecord  = false;
    bool         prepassTiled = false;
    std::uint8_t tilingByte   = 0;
    const auto   gate         = RootGate(root, graphics, &tilingByte);
    if (gate != IndexedBufferGate::Unreadable)
        shape.tilingByte = tilingByte;
    switch (gate)
    {
        case IndexedBufferGate::Admit:
            break;
        case IndexedBufferGate::TiledPrepassRecord:
            if (!tiledCvar || !folds.tiledPrepass)
                return IndexedBufferFallback::Tiling;
            if (folds.indexCount > 0xFFFF)
            {
                shape.prepassRefused = PrepassRefusal::IndexCount;
                return IndexedBufferFallback::TiledPrepass;
            }
            tiledRecord  = true;
            prepassTiled = true;
            break;
        case IndexedBufferGate::TiledRecord:
            if (!tiledCvar)
                return IndexedBufferFallback::Tiling;
            tiledRecord = true;
            break;
        case IndexedBufferGate::TilingSet:
            return IndexedBufferFallback::Tiling;
        case IndexedBufferGate::Unreadable:
            return IndexedBufferFallback::Unreadable;
    }
    std::uint32_t dirtyLow = 0;
    if (!root.Read(graphics + kIndexedBufferDirtyLowOffset, dirtyLow))
        return IndexedBufferFallback::Unreadable;
    if (prepassTiled)
    {
        // Bit 0x40 changes only ring words, the cursor and G+0x319C in 0x826ADD88 and 0x826AC8C8, so the dirty guards
        // below cover it. The ring wrap and the tile list growth reach callees with indirect targets; the entry words decide both.
        bool       refuse = false, failed = false;
        const auto reason = [&](PrepassRefusal why)
        {
            if (!refuse)
                shape.prepassRefused = why;
            refuse = true;
        };
        const auto word = [&](std::uint32_t offset, std::uint32_t& value)
        {
            if (graphics > 0xFFFFFFFFU - (offset + 3) || !root.Read(graphics + offset, value))
            {
                failed = true;
                return false;
            }
            return true;
        };
        // In 64 bits, so a range past 2^32 does not hide an overlap.
        const std::uint64_t blockEnd = std::uint64_t{ graphics } + kIndexedBufferPrepassDeviceSpan;
        const auto          inBlock  = [&](std::uint64_t address, std::uint64_t bytes)
        {
            return address < blockEnd && graphics < address + bytes;
        };
        // The Original's stack saves, its first two ring stores and its tile record write guest memory, and the
        // consume does not. The entry-state tests above assume none of them lands in the words they read.
        if (reach.Overlaps(graphics, kIndexedBufferPrepassDeviceSpan))
            reason(PrepassRefusal::StackReach);
        std::uint32_t cursor = 0, softLimit = 0, tileCursor = 0, tileEnd = 0, pointer = 0;
        if (word(kIndexedBufferCursorOffset, cursor))
        {
            if (inBlock(std::uint64_t{ cursor } + 4, 8))
                reason(PrepassRefusal::AliasRing);
            if (word(kIndexedBufferSoftLimitOffset, softLimit) && cursor > softLimit)
                reason(PrepassRefusal::Cursor);
        }
        if (word(kIndexedBufferStatePointerOffset, pointer) && (inBlock(pointer, 4) || inBlock(std::uint64_t{ pointer } + 24, 4)))
            reason(PrepassRefusal::AliasStatePointer);
        const bool haveCursor = word(kTileListCursorOffset, tileCursor);
        const bool haveEnd    = word(kIndexedBufferTileEndOffset, tileEnd);
        if (haveCursor && inBlock(tileCursor, 16))
            reason(PrepassRefusal::AliasTileRecord);
        // Unsigned, as the root compares: the growth when the record does not fit.
        if (haveCursor && haveEnd && tileCursor + 16 > tileEnd)
            reason(PrepassRefusal::TileRecord);
        if (refuse)
            return IndexedBufferFallback::TiledPrepass;
        if (failed)
            return IndexedBufferFallback::Unreadable;
    }
    std::optional<std::uint8_t> stream0;
    if (stride)
    {
        std::uint32_t word = stride->value, recorded = 0, vertex = 0;
        if (stride->inStack && (word > 0xFFFFFFFFU - 3 || !root.Read(word, word)))
            return IndexedBufferFallback::Unreadable;
        if (!root.Read(graphics + kIndexedBufferStrideByteOffset, recorded) || !root.Read(graphics + kIndexedBufferVertexShaderOffset, vertex))
            return IndexedBufferFallback::Unreadable;
        if (((word >> 2) & 0xFF) != (recorded >> 24) && vertex)
            dirtyLow |= kIndexedBufferStrideDirty;
        stream0 = static_cast<std::uint8_t>(word >> 2);
    }
    const bool                      stateDirty  = dirtyLow & kIndexedBufferDirtyLowMask;
    bool                            vertexFetch = false;
    std::optional<ModeFoldReplay>   modeFold;
    std::optional<FetchMissReplay>  fetchMiss;
    std::optional<DirtyStoreReplay> dirtyStores;
    const auto                      dirtyRefusal = [&](IndexedBufferFallback fallback, PrepassRefusal why)
    {
        if (!prepassTiled)
            return fallback;
        shape.prepassRefused = why;
        return IndexedBufferFallback::TiledPrepass;
    };
    if (stateDirty)
    {
        if (!dirtyCvar)
            return dirtyRefusal(IndexedBufferFallback::StateDirty, PrepassRefusal::DirtyOff);
        switch (CheckDirtyState(RootWords(root), graphics, dirtyLow, stream0))
        {
            case IndexedBufferDirtyState::Holds:
                break;
            case IndexedBufferDirtyState::Recorded:
                return dirtyRefusal(IndexedBufferFallback::DirtyRecorded, PrepassRefusal::DirtyRecorded);
            case IndexedBufferDirtyState::ModeToggle:
                modeFold.emplace();
                if (const auto refused = CheckModeFold(root, reach, graphics, dirtyLow, true, *modeFold))
                {
                    shape.modeFoldRefused = refused;
#if REREVVED_DEVELOPER
                    if (!stride)
                        LeanAdd(dirtyModeDirtySetCounts[DirtySetKey(dirtyLow)], 1);
#endif
                    return dirtyRefusal(IndexedBufferFallback::DirtyMode, PrepassRefusal::DirtyMode);
                }
                break;
            case IndexedBufferDirtyState::ZPrepass:
                return dirtyRefusal(IndexedBufferFallback::DirtyZPrepass, PrepassRefusal::DirtyZPrepass);
            case IndexedBufferDirtyState::VertexFetch:
                if (linkageCvar)
                {
                    const auto differs = FetchLinkageDiffers(RootWords(root), graphics);
                    if (!differs)
                        return IndexedBufferFallback::Unreadable;
                    if (*differs)
                        break;
                }
                {
                    const auto differs = FetchLinkageDiffers(RootWords(root), graphics);
                    if (!differs)
                        return IndexedBufferFallback::Unreadable;
                    if (*differs)
                    {
                        modeFold.emplace();
                        if (const auto refused = CheckModeFold(root, reach, graphics, dirtyLow, false, *modeFold))
                        {
                            shape.modeFoldRefused = refused;
                            return dirtyRefusal(IndexedBufferFallback::DirtyVertexFetch, PrepassRefusal::DirtyVertexFetch);
                        }
                        break;
                    }
                }
                if (folds.fetchMiss)
                {
                    FetchMissReplay replay;
                    const auto      refused = PlanFetchMiss(root, reach, frame.sp, graphics, dirtyLow, replay);
#if REREVVED_DEVELOPER
                    NoteFetchMissDiagnostics(root, reach, frame.sp, graphics, dirtyLow, refused);
#endif
                    if (refused)
                        shape.fetchMissRefused = refused;
                    else
                    {
                        fetchMiss.emplace(std::move(replay));
                        break;
                    }
                }
                // The host derives the patched VS from the shader's templates, so the
                // words the skipped patch would write are not read from guest memory.
                if (!vertexFetchCvar)
                    return dirtyRefusal(IndexedBufferFallback::DirtyVertexFetch, PrepassRefusal::DirtyVertexFetch);
                vertexFetch = true;
                break;
            case IndexedBufferDirtyState::Unreadable:
                return IndexedBufferFallback::Unreadable;
        }
        // The user-pointer wrappers model their own 0x826ADD88 stores in the reservation verdict. The additional
        // store plan runs only with the prepass cvar.
        if (shape.prepassCvar)
        {
            DirtyStoreReplay stores;
            if (const auto refused = PlanDirtyStores(root, reach, graphics, dirtyLow, modeFold.has_value() || fetchMiss.has_value(), vertexFetch, tiledRecord, stores))
            {
                shape.dirtyStoreRefused = refused;
                return dirtyRefusal(IndexedBufferFallback::DirtyStore, PrepassRefusal::DirtyStore);
            }
            dirtyStores.emplace(std::move(stores));
        }
    }
    if (tiledRecord)
    {
        switch (CheckTiledState(RootWords(root), graphics))
        {
            case IndexedBufferTiledState::Holds:
                break;
            case IndexedBufferTiledState::Tripped:
                return IndexedBufferFallback::TiledState;
            case IndexedBufferTiledState::Unreadable:
                return IndexedBufferFallback::Unreadable;
        }
    }
    shape = { tiledRecord, stateDirty, vertexFetch, modeFold, std::nullopt, std::move(fetchMiss), shape.fetchMissRefused, shape.tilingByte, std::nullopt, std::move(dirtyStores), std::nullopt, shape.prepassCvar };
    return std::nullopt;
}

std::optional<IndexedBufferFallback> IndexedBufferConsumeVerdict(const NativeDrawScope& scope, std::uint32_t graphics, bool diagnostics, ConsumeShape& shape, std::uint32_t indexCount) noexcept
{
    NativeDrawRootView root;
    if (const auto fallback = ConsumeStateVerdict(scope, graphics, IndexedBufferTiledConsumeRequested(), IndexedBufferDirtyConsumeRequested(), DirtyVertexFetchConsumeRequested(), false, { IndexedBufferFetchMissRequested(), IndexedBufferTiledPrepassRequested(), indexCount }, nullptr, { scope.EntryPcr(), scope.EntryStack() }, kIndexedBufferStackFootprint, {}, root, shape))
        return fallback;
    if (diagnostics || root.effectSample)
        return IndexedBufferFallback::Diagnostics;
    return std::nullopt;
}

static bool PreflightDrawDirtyClearWords(const NativeDrawRootView& root, std::uint32_t graphics) noexcept
{
    for (std::uint32_t offset = 0; offset < 0x28; offset += 4)
    {
        std::uint32_t value = 0;
        if (!root.Read(graphics + offset, value) || !root.writable(root.base, graphics + offset, 4))
            return false;
    }
    return true;
}

bool PreflightDrawDirtyClear(const NativeDrawRootView& root, std::uint32_t graphics) noexcept
{
    if (!root.read || !root.write || !root.writable || !graphics || (graphics & 7) || graphics > UINT32_MAX - 0x27)
        return false;
    if (root.dirtyClearBlock && ProveDirtyClearBlock(root, graphics))
    {
        if (!DirtyClearBlockVerifying() || PreflightDrawDirtyClearWords(root, graphics))
            return true;
        NoteDirtyClearBlockMismatch();
        return false;
    }
    return PreflightDrawDirtyClearWords(root, graphics);
}

void ReplayDrawDirtyClear(const NativeDrawRootView& root, std::uint32_t graphics, bool rearm) noexcept
{
    // Zero std sites: .91.cpp:13400/13418/13543/13588/13675 (IndexedBuffer),
    // .150.cpp:12658/12676/12801/12846/12933 (IndexedUp lowerer), and
    // .79.cpp:13056/13074/13199/13244/13331 (NonindexedUp sink).
    if (!root.dirtyClearBlock || !ReplayDirtyClearBlock(root, graphics))
        for (std::uint32_t offset = 0; offset < 0x28; offset += 8)
        {
            root.write(root.base, graphics + offset, 0);
            root.write(root.base, graphics + offset + 4, 0);
        }
    if (rearm)
    {
        // std at 826A3520 (IndexedUp) / 826A2FD8 (NonindexedUp).
        root.write(root.base, graphics + 0x18, 0);
        root.write(root.base, graphics + 0x1C, 1);
    }
}

bool ConsumeIndexedBuffer(const NativeDrawScope& scope, const PPCContext& ctx, bool diagnostics) noexcept
{
    if (!IndexedBufferConsumeRequested()) [[likely]]
    {
        CountCensusOriginal(CensusEntry::IndexedBuffer, CensusCause::Off);
        return false;
    }
    // Held until the decision (and any guest store) is done; a withdrawal waits for it.
    const RingStubLease lease;
    if (!lease) [[unlikely]]
    {
        CountCensusOriginal(CensusEntry::IndexedBuffer, CensusCause::Lease);
        return false;
    }
    const NativeDrawPageScope pages;
    ConsumeShape              shape;
    auto                      verdict = IndexedBufferConsumeVerdict(scope, ctx.r3.u32, diagnostics, shape, ctx.r7.u32);
    const auto                root    = CurrentNativeDrawRoot();
    // A block proof never outlives this call, whichever way it ends.
    const DirtyClearProofGuard proofGuard(root);
    if (!verdict && !PreflightDrawDirtyClear(root, ctx.r3.u32))
        verdict = IndexedBufferFallback::Unreadable;
#if REREVVED_DEVELOPER
    if (shape.fetchMissRefused)
        LeanAdd(fetchMissRefusedCounts[static_cast<std::size_t>(*shape.fetchMissRefused)], 1);
#endif
    if (!verdict)
    {
        // The planned stores come before the dirty clears. A store the writer rejects after its writable check leaves a partial
        // replay no Original may follow, as for the fetch miss replay: the fault handler, else a terminate.
        bool replayed = true;
        if (shape.prepassCvar) [[unlikely]]
        {
            replayed = !shape.dirtyStores || ReplayDirtyStores(root, ctx.r3.u32, *shape.dirtyStores);
#if REREVVED_DEVELOPER
            if (replayed && shape.dirtyStores)
                for (std::size_t i = 0; i < dirtyStoreModelledCounts.size(); ++i)
                    if (shape.dirtyStores->modelled & (1U << i))
                        LeanAdd(dirtyStoreModelledCounts[i], 1);
#endif
        }
        const bool missReplayed = !shape.fetchMiss || ReplayFetchMiss(root, ctx.r3.u32, *shape.fetchMiss);
#if REREVVED_DEVELOPER
        if (!missReplayed)
            LeanAdd(fetchMissFailedCount, 1);
#endif
        if (!replayed || !missReplayed)
        {
            if (const auto handler = fetchMissFault.load(std::memory_order_acquire))
            {
                handler();
                return true;
            }
            std::fputs("fetch_miss_replay_fault: a proven store failed; Original forbidden\n", stderr);
            std::fflush(stderr);
            std::terminate();
        }
        noteConsumed(shape.tiled, shape.dirty, shape.vertexFetch, shape.fetchMiss.has_value(), shape.tiled && shape.tilingByte == kIndexedBufferTiledPrepassByte);
        if (shape.vertexFetch || shape.fetchMiss)
            NoteVertexFetchConsume(ctx.r3.u32, nullptr);
        if (shape.modeFold)
        {
            ReplayModeFold(root, ctx.r3.u32, *shape.modeFold);
#if REREVVED_DEVELOPER
            LeanAdd(modeFoldCounts[shape.modeFold->inlineModes ? 2 : (shape.modeFold->control && *shape.modeFold->control & 1 ? 0 : 1)], 1);
#endif
        }
        ReplayDrawDirtyClear(root, ctx.r3.u32, false);
        CountCensusConsumed(CensusEntry::IndexedBuffer);
        return true;
    }
    if (shape.prepassCvar) [[unlikely]]
        noteRefusal(*verdict, shape);
    else
        noteFallback(*verdict);
#if REREVVED_DEVELOPER
    if ((*verdict == IndexedBufferFallback::Tiling || *verdict == IndexedBufferFallback::TiledPrepass) && shape.tilingByte && OriginalCensusRequested())
        CountCensusTilingByte(*shape.tilingByte);
    if (*verdict == IndexedBufferFallback::DirtyVertexFetch)
        LeanAdd(fetchRouteCounts[static_cast<std::size_t>(ClassifyFetchRoute(root.read, root.base, ctx.r3.u32, std::nullopt))], 1);
    if (*verdict == IndexedBufferFallback::DirtyMode)
        LeanAdd(modeRowCounts[ClassifyModeRow(root.read, root.base, ctx.r3.u32)], 1);
    if (shape.modeFoldRefused)
        LeanAdd(modeFoldRefusedCounts[static_cast<std::size_t>(*shape.modeFoldRefused)], 1);
#endif
    CountCensusOriginal(CensusEntry::IndexedBuffer, CensusCause::Refused);
    return false;
}

#if REREVVED_DEVELOPER
IndexedBufferConsumeCounts TakeIndexedBufferConsumeCounts() noexcept
{
    static std::mutex          drain;
    const std::lock_guard      lock(drain);
    IndexedBufferConsumeCounts counts;
    for (std::size_t subset = 0; subset < consumedCounts.size(); ++subset)
    {
        const auto taken = consumedCounts[subset].Drain();
        counts.consumed += taken;
        if (subset & 1)
            counts.consumedTiled += taken;
        if (subset & 2)
            counts.consumedDirty += taken;
        if (subset & 4)
            counts.consumedDirtyVertexFetch += taken;
        if (subset & 8)
            counts.fetchMissServed += taken;
    }
    counts.consumedTiledPrepass = consumedPrepassCount.Drain();
    for (std::size_t i = 0; i < kIndexedBufferFallbackCount; ++i)
        counts.fallback[i] = fallbackCounts[i].Drain();
    for (std::size_t i = 0; i < kFetchRouteCount; ++i)
        counts.fetchRoute[i] = fetchRouteCounts[i].Drain();
    for (std::size_t i = 0; i < kModeRowCount; ++i)
        counts.modeRow[i] = modeRowCounts[i].Drain();
    for (std::size_t i = 0; i < counts.modeFold.size(); ++i)
        counts.modeFold[i] = modeFoldCounts[i].Drain();
    for (std::size_t i = 0; i < kModeFoldGuardCount; ++i)
        counts.modeFoldRefused[i] = modeFoldRefusedCounts[i].Drain();
    counts.fetchMissFailed = fetchMissFailedCount.Drain();
    for (std::size_t i = 0; i < kFetchMissRefusalCount; ++i)
        counts.fetchMissRefused[i] = fetchMissRefusedCounts[i].Drain();
    std::uint64_t plainStore = 0, prepassStore = 0, prepassTotal = 0;
    for (std::size_t i = 0; i < kDirtyStoreGuardCount; ++i)
    {
        const auto plain                   = dirtyStoreRefusedCounts[0][i].Drain();
        const auto z                       = dirtyStoreRefusedCounts[1][i].Drain();
        counts.dirtyStoreRefused[i]        = plain + z;
        counts.dirtyStoreRefusedPrepass[i] = z;
        plainStore += plain;
        prepassStore += z;
    }
    for (std::size_t i = 0; i < kPrepassRefusalCount; ++i)
    {
        counts.prepassRefused[i] = i == static_cast<std::size_t>(PrepassRefusal::DirtyStore) ? prepassStore : prepassRefusedCounts[i].Drain();
        prepassTotal += counts.prepassRefused[i];
    }
    counts.consumedHizEmit    = dirtyStoreModelledCounts[0].Drain();
    counts.consumedHizPending = dirtyStoreModelledCounts[1].Drain();
    counts.consumedSticky     = dirtyStoreModelledCounts[2].Drain();
    for (std::size_t i = 0; i < counts.fetchMissDirtySet.size(); ++i)
    {
        counts.fetchMissDirtySet[i] = fetchMissDirtySetCounts[i].Drain();
        counts.dirtyModeSet[i]      = dirtyModeDirtySetCounts[i].Drain();
    }
    for (std::size_t i = 0; i < kFetchMissNextCount; ++i)
        counts.fetchMissNext[i] = fetchMissNextCounts[i].Drain();
    for (std::size_t i = 0; i < kFetchMissHizCount; ++i)
        counts.fetchMissHiz[i] = fetchMissHizCounts[i].Drain();
    counts.fallback[static_cast<std::size_t>(IndexedBufferFallback::DirtyStore)] += plainStore;
    counts.fallback[static_cast<std::size_t>(IndexedBufferFallback::TiledPrepass)] += prepassTotal;
    return counts;
}

std::string FormatIndexedBufferConsumeCounts(const IndexedBufferConsumeCounts& counts)
{
    std::string fields = std::format(" draw_consumed_indexed_buffer={} draw_consumed_indexed_buffer_tiled={} draw_consumed_indexed_buffer_tiled_prepass={} draw_consumed_indexed_buffer_dirty={} draw_consumed_indexed_buffer_dirty_vertex_fetch={}",
                                     counts.consumed,
                                     counts.consumedTiled,
                                     counts.consumedTiledPrepass,
                                     counts.consumedDirty,
                                     counts.consumedDirtyVertexFetch);
    for (std::size_t i = 0; i < kIndexedBufferFallbackCount; ++i)
        if (counts.fallback[i])
            fields += std::format(" draw_fallback_indexed_buffer_{}={}", kIndexedBufferFallbackNames[i], counts.fallback[i]);
    for (std::size_t i = 0; i < kFetchRouteCount; ++i)
        if (counts.fetchRoute[i])
            fields += std::format(" draw_fetch_route_indexed_buffer_{}={}", kFetchRouteNames[i], counts.fetchRoute[i]);
    for (std::size_t i = 0; i < kModeRowCount; ++i)
        if (counts.modeRow[i])
        {
            const auto row = i / kFetchRouteCount;
            fields += std::format(" draw_mode_row_indexed_buffer_{}_{}_{}={}", row & 2 ? "live_ps" : "null_ps", row & 1 ? "f1" : "f0", kFetchRouteNames[i % kFetchRouteCount], counts.modeRow[i]);
        }
    for (std::size_t i = 0; i < counts.modeFold.size(); ++i)
        if (counts.modeFold[i])
            fields += std::format(" draw_mode_fold_indexed_buffer_{}={}", i == 0 ? "null_ps" : i == 1 ? "live_ps"
                                                                                                      : "linkage",
                                  counts.modeFold[i]);
    for (std::size_t i = 0; i < kModeFoldGuardCount; ++i)
        if (counts.modeFoldRefused[i])
            fields += std::format(" draw_mode_fold_refused_indexed_buffer_{}={}", kModeFoldGuardNames[i], counts.modeFoldRefused[i]);
    if (counts.fetchMissServed)
        fields += std::format(" draw_fetch_miss_indexed_buffer_served={}", counts.fetchMissServed);
    if (counts.fetchMissFailed)
        fields += std::format(" draw_fetch_miss_indexed_buffer_failed={}", counts.fetchMissFailed);
    for (std::size_t i = 0; i < kFetchMissRefusalCount; ++i)
        if (counts.fetchMissRefused[i])
            fields += std::format(" draw_fetch_miss_refused_indexed_buffer_{}={}", kFetchMissRefusalNames[i], counts.fetchMissRefused[i]);
    for (std::size_t i = 0; i < kPrepassRefusalCount; ++i)
        if (counts.prepassRefused[i])
            fields += std::format(" draw_prepass_refused_indexed_buffer_{}={}", kPrepassRefusalNames[i], counts.prepassRefused[i]);
    for (std::size_t i = 0; i < kDirtyStoreGuardCount; ++i)
        if (counts.dirtyStoreRefused[i])
            fields += std::format(" draw_dirty_store_refused_indexed_buffer_{}={}", kDirtyStoreGuardNames[i], counts.dirtyStoreRefused[i]);
    for (std::size_t i = 0; i < kDirtyStoreGuardCount; ++i)
        if (counts.dirtyStoreRefusedPrepass[i])
            fields += std::format(" draw_dirty_store_refused_prepass_indexed_buffer_{}={}", kDirtyStoreGuardNames[i], counts.dirtyStoreRefusedPrepass[i]);
    if (counts.consumedHizEmit)
        fields += std::format(" draw_consumed_indexed_buffer_dirty_store_hiz_emit={}", counts.consumedHizEmit);
    if (counts.consumedHizPending)
        fields += std::format(" draw_consumed_indexed_buffer_dirty_store_hiz_pending={}", counts.consumedHizPending);
    if (counts.consumedSticky)
        fields += std::format(" draw_consumed_indexed_buffer_dirty_store_sticky={}", counts.consumedSticky);
    for (std::size_t i = 0; i < counts.fetchMissDirtySet.size(); ++i)
        if (counts.fetchMissDirtySet[i])
            fields += std::format(" draw_fetch_miss_dirty_set_indexed_buffer_0x{:X}={}", i << 17, counts.fetchMissDirtySet[i]);
    for (std::size_t i = 0; i < kFetchMissNextCount; ++i)
        if (counts.fetchMissNext[i])
            fields += std::format(" draw_fetch_miss_next_indexed_buffer_{}={}", kFetchMissNextNames[i], counts.fetchMissNext[i]);
    for (std::size_t i = 0; i < kFetchMissHizCount; ++i)
        if (counts.fetchMissHiz[i])
            fields += std::format(" draw_fetch_miss_hiz_{}={}", kFetchMissHizNames[i], counts.fetchMissHiz[i]);
    for (std::size_t i = 0; i < counts.dirtyModeSet.size(); ++i)
        if (counts.dirtyModeSet[i])
            fields += std::format(" draw_dirty_mode_dirty_set_indexed_buffer_0x{:X}={}", i << 17, counts.dirtyModeSet[i]);
    return fields;
}

#endif

#if REREVVED_DEVELOPER
bool TileListObservationRequested() noexcept
{
    return (IndexedBufferConsumeRequested() && IndexedBufferTiledConsumeRequested()) || (UserPointerConsumeRequested() && UserPointerTiledConsumeRequested()) ||
           LowererTileListObservationRequested();
}

void ObserveTileList(IRingStubMemory& memory, std::uint32_t graphics) noexcept
{
    std::optional<std::uint32_t> chunk, cursor;
    if (graphics && graphics <= 0xFFFFFFFFU - (kTileListCursorOffset + 3))
    {
        chunk  = memory.Read32(graphics + kTileListChunkOffset);
        cursor = memory.Read32(graphics + kTileListCursorOffset);
    }
    NoteTileList(chunk && cursor ? ClassifyTileList(*chunk, *cursor) : TileListShape{ 0, false, true });
}

void NoteTileList(const TileListShape& shape) noexcept
{
    if (shape.misaligned)
        LeanAdd(listMisaligned, 1);
    else if (shape.empty)
        LeanAdd(listEmpty, 1);
    LeanAdd(listRecords, shape.records);
}

TileListCounts TakeTileListCounts() noexcept
{
    static std::mutex     drain;
    const std::lock_guard lock(drain);
    return { listRecords.Drain(), listEmpty.Drain(), listMisaligned.Drain() };
}

std::string FormatTileListCounts(const TileListCounts& counts)
{
    return std::format(" tiling_list_records={} tiling_list_empty={} tiling_list_misaligned={}", counts.records, counts.empty, counts.misaligned);
}
#endif

} // namespace rerevved::gpu::guest_d3d
