#include "user_pointer_consume.h"

#include "lowerer_derive.h"
#include "native_draw_dispatch.h"
#include "original_census.h"
#include "owned_state.h"
#include "ring_stubs.h"
#include "ring_words.h"

#include <rex/cvar.h>
#include <rex/ppc/context.h>

#include <atomic>
#include <format>
#include <utility>

REXCVAR_DEFINE_BOOL(native_consume_user_pointer,
                    true,
                    "ReRevved",
                    "On by default for renderer=native with native_ring_stubs: skip the IndexedUp and NonindexedUp draw wrappers' Original on untiled "
                    "roots whose dirty low word, with the bit 0x80000 their nested call sets for a changed stride, has no bit of 0x1E0000 and no "
                    "diagnostic needs their body")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(native_consume_user_pointer_tiled,
                    true,
                    "ReRevved",
                    "On by default, with native_consume_user_pointer: also skip the wrappers' Original on roots whose tiling byte is exactly 0x21 "
                    "when the bracket tripwires hold")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(native_consume_user_pointer_dirty,
                    true,
                    "ReRevved",
                    "On by default, with native_consume_user_pointer: also skip the wrappers' Original on roots with a dirty bit of 0x1E0000 when "
                    "the shader-state guards hold")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rerevved::gpu::guest_d3d
{

namespace
{

#if REREVVED_DEVELOPER
std::array<std::atomic<std::uint64_t>, kUserPointerWrapperCount * 8>                                       consumedCounts{};
std::array<std::array<std::atomic<std::uint64_t>, kIndexedBufferFallbackCount>, kUserPointerWrapperCount>  fallbackCounts{};
std::array<std::array<std::atomic<std::uint64_t>, kUserPointerReservationCount>, kUserPointerWrapperCount> reservationCounts{};
std::array<std::array<std::atomic<std::uint64_t>, 16>, kUserPointerWrapperCount>                           flushDirtyBitCounts{};
std::array<std::atomic<std::uint64_t>, kUserPointerWrapperCount>                                           flushDirtyExactCounts{};
std::array<std::array<std::atomic<std::uint64_t>, kUserPointerDirtyGuardCount>, kUserPointerWrapperCount>  dirtyGuardCounts{};
std::array<std::array<std::atomic<std::uint64_t>, kFetchRouteCount>, kUserPointerWrapperCount>             fetchRouteCounts{};
#endif

void noteConsumed([[maybe_unused]] UserPointerWrapper wrapper, [[maybe_unused]] bool tiled, [[maybe_unused]] bool dirty, [[maybe_unused]] bool vertexFetch) noexcept
{
#if REREVVED_DEVELOPER
    consumedCounts[static_cast<std::size_t>(wrapper) * 8 + ((tiled ? 1 : 0) | (dirty ? 2 : 0) | (vertexFetch ? 4 : 0))].fetch_add(1, std::memory_order_relaxed);
#endif
}

void noteFallback([[maybe_unused]] UserPointerWrapper wrapper, [[maybe_unused]] UserPointerFallback reason) noexcept
{
#if REREVVED_DEVELOPER
    fallbackCounts[static_cast<std::size_t>(wrapper)][static_cast<std::size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
#endif
}

std::optional<UserPointerFallback> refuseReservation([[maybe_unused]] UserPointerWrapper wrapper, [[maybe_unused]] UserPointerReservation cause) noexcept
{
#if REREVVED_DEVELOPER
    reservationCounts[static_cast<std::size_t>(wrapper)][static_cast<std::size_t>(cause)].fetch_add(1, std::memory_order_relaxed);
#endif
    return UserPointerFallback::Reservation;
}

void noteFlushDirty([[maybe_unused]] UserPointerWrapper wrapper, [[maybe_unused]] const std::array<std::uint64_t, 5>& dirty) noexcept
{
#if REREVVED_DEVELOPER
    const auto slot = static_cast<std::size_t>(wrapper);
    flushDirtyBitCounts[slot][(static_cast<std::uint32_t>(dirty[2]) & kLowererDirtyShaderMask) >> 17].fetch_add(1, std::memory_order_relaxed);
    if (dirty == std::array<std::uint64_t, 5>{ 0, 0, kIndexedBufferStrideDirty, 0, 0 })
        flushDirtyExactCounts[slot].fetch_add(1, std::memory_order_relaxed);
#endif
}

void noteDirtyGuard([[maybe_unused]] UserPointerWrapper wrapper, [[maybe_unused]] UserPointerDirtyGuard guard) noexcept
{
#if REREVVED_DEVELOPER
    dirtyGuardCounts[static_cast<std::size_t>(wrapper)][static_cast<std::size_t>(guard)].fetch_add(1, std::memory_order_relaxed);
#endif
}

void noteFetchRoute([[maybe_unused]] UserPointerWrapper wrapper, [[maybe_unused]] const NativeDrawRootView& root, [[maybe_unused]] std::uint32_t graphics, [[maybe_unused]] const EntryStride& stride) noexcept
{
#if REREVVED_DEVELOPER
    auto       word  = stride.value;
    const auto route = stride.inStack && !root.Read(word, word) ? FetchRoute::Unreadable : ClassifyFetchRoute(root.read, root.base, graphics, static_cast<std::uint8_t>(word >> 2));
    fetchRouteCounts[static_cast<std::size_t>(wrapper)][static_cast<std::size_t>(route)].fetch_add(1, std::memory_order_relaxed);
#endif
}

template <class Read>
std::optional<UserPointerFallback> reservationAfterFlush(UserPointerWrapper wrapper, const PPCContext& ctx, const Read& read, LowererWatch watch, std::uint32_t modes, std::uint32_t passedStride, std::uint64_t flush, bool refuseWrap) noexcept
{
    const auto refuse = [wrapper](UserPointerReservation cause)
    {
        return refuseReservation(wrapper, cause);
    };
    const auto g   = ctx.r3.u32;
    const auto end = std::uint64_t{ watch.cursor } + 4 * flush;
    if (end > UINT32_MAX - 164)
        return refuse(UserPointerReservation::CursorMargin);
    if (end > watch.limit38)
        return refuse(UserPointerReservation::SoftLimit);
    if (end >= watch.limit34)
        return refuse(UserPointerReservation::HardLimit);
    if (modes & 0x01000000)
    {
        std::uint32_t cursor = 0, limit = 0;
        if (!read(g + 0x33C8, cursor) || !read(g + 0x33CC, limit))
            return UserPointerFallback::Unreadable;
        if (std::uint64_t{ cursor } + 16 > limit)
            return refuse(UserPointerReservation::TileList);
    }
    const auto product = [](std::uint32_t count, std::uint32_t bytes)
    {
        return static_cast<std::uint32_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(count)) * static_cast<std::int32_t>(bytes)) & ~3U;
    };
    const std::array<std::uint32_t, 2> sizes{
        product(wrapper == UserPointerWrapper::IndexedUp ? ctx.r6.u32 : ctx.r5.u32, passedStride),
        ((ctx.r9.u32 & 4) ? ctx.r7.u32 : (ctx.r7.u32 + 1) >> 1) << 2
    };
    ResolveWatch view;
    if (watch.poolObject)
    {
        const auto fields = std::uint64_t{ watch.poolObject } + 152;
        if (fields + 8 > (std::uint64_t{ 1 } << 32) || (fields < std::uint64_t{ g } + 0x28 && fields + 8 > g))
            return refuse(UserPointerReservation::PoolFields);
        if (!read(static_cast<std::uint32_t>(fields), watch.poolBase) || !read(static_cast<std::uint32_t>(fields + 4), watch.poolSize))
            return UserPointerFallback::Unreadable;
        if (!watch.poolBase || std::uint64_t{ watch.poolBase } + (watch.poolSize & ~3U) > UINT32_MAX)
            return refuse(UserPointerReservation::PoolExtent);
    }
    else
    {
        std::uint32_t block = 0;
        if (!read(g + 0x3A3C, view.sideEnd) || !read(g + 0x3A50, view.wrapLimit) || !read(g + 0x3A48, view.segment) ||
            !read(g + 0x33B4, view.bracketNext) || !read(g + 0x2A90, block) || !block || block > UINT32_MAX - 7 || !read(block + 4, view.progress))
            return UserPointerFallback::Unreadable;
        if (block + 4 < std::uint64_t{ g } + 0x28 && std::uint64_t{ block } + 8 > g)
            return refuse(UserPointerReservation::ProgressAlias);
        view.limit34 = watch.limit34;
        view.bracket = watch.bracket;
        view.poolPos = watch.poolPos;
        view.wrapPos = watch.wrapPos;
    }
    const unsigned takes = wrapper == UserPointerWrapper::IndexedUp ? 2 : 1;
    for (unsigned i = 0; i < takes; ++i)
    {
        const auto bytes      = sizes[i];
        const auto refuseTake = [&](UserPointerReservation vertexCause)
        {
            return refuse(static_cast<UserPointerReservation>(static_cast<std::size_t>(vertexCause) + i));
        };
        if (std::uint64_t{ watch.poolUsed } + bytes > UINT32_MAX ||
            (watch.poolUsed + bytes > watch.poolThreshold && !watch.bracket))
            return refuseTake(UserPointerReservation::VertexThreshold);
        watch.poolUsed += bytes;
        if (watch.poolObject)
        {
            const auto top = watch.poolPos ? watch.poolPos : watch.poolBase + (watch.poolSize & ~3U);
            if (top < bytes)
                return refuseTake(UserPointerReservation::VertexFixedUnderflow);
            const auto buffer = (top - bytes) & ~15U;
            const auto delta  = top - buffer;
            if (!buffer || buffer < end + 164 || watch.limit34 < delta || watch.limit38 < delta)
                return refuseTake(UserPointerReservation::VertexFixedCandidate);
            watch.limit34 -= delta;
            watch.limit38 -= delta;
            watch.poolPos = buffer;
        }
        else
        {
            const auto start    = view.poolPos ? std::uint64_t{ view.poolPos } : std::uint64_t{ view.limit34 } + 60;
            const auto firstEnd = ((start + 15) & ~std::uint64_t{ 15 }) + bytes;
            const auto wrapEnd  = ((std::uint64_t{ view.wrapPos } + 15) & ~std::uint64_t{ 15 }) + bytes;
            if (firstEnd > UINT32_MAX || (firstEnd > view.sideEnd && wrapEnd > UINT32_MAX))
                return refuseTake(UserPointerReservation::VertexNullArithmetic);
            const auto take = ModelNullPoolAllocator(view, bytes, 16);
            if (!take.ok || take.end == bytes)
                return refuseTake(UserPointerReservation::VertexNullModel);
            if (take.waits)
                return refuseTake(UserPointerReservation::VertexNullWait);
            if (refuseWrap && take.wrap)
                return refuseTake(UserPointerReservation::VertexNullWrap);
            (take.wrap ? view.wrapPos : view.poolPos) = take.end;
        }
    }
    return std::nullopt;
}

struct ShaderDirtyReplay
{
    std::uint32_t shadow28 = 0;
    std::uint64_t first = 0, second = 0;
    std::uint32_t shadow24 = 0, shadow20 = 0, stampAddress = 0, stamp = 0;
    // 0x826ADA38 stores this word instead of the stamp, and caches the stride in reverse order.
    std::optional<std::uint32_t> inlineModes;
};

struct DirtyReplay
{
    std::optional<std::uint32_t>     hiz;
    std::optional<ShaderDirtyReplay> fetch;
};

// Rows of G+0x10 & 0x1E0000 whose 0x826ADD88 effects are known. A fetch row's shadows, cached stride and stamp or
// flag are replayed, and so is a changed G+0x2940; every other CPU store they reach must leave its value unchanged.
// The first failed guard is returned; `words` is the flush bound on success.
template <class Read>
std::optional<UserPointerDirtyGuard> shaderDirtyGuard(std::uint32_t g, const Read& read, const NativeDrawRootView& root, const StackReach& reach, const LowererWatch& watch, std::uint64_t mask, std::uint32_t modes, std::uint32_t passedStride, bool vertexFetch, std::uint64_t& words, DirtyReplay& replay) noexcept
{
    using Guard          = UserPointerDirtyGuard;
    const auto row       = static_cast<std::uint32_t>(watch.dirty[2]) & kLowererDirtyShaderMask;
    const bool inlineRow = row == 0x120000;
    const bool fetchRow  = row == 0x1A0000 || row == 0x1E0000 || inlineRow;
    if (!fetchRow && row != 0x20000)
        return Guard::Row;
    const std::uint64_t vs     = watch.vertexShader;
    std::uint32_t       psWord = 0;
    if (!read(g + kIndexedBufferPixelShaderOffset, psWord))
        return Guard::Extent;
    const std::uint64_t ps = psWord;
    if (!vs || !ps)
        return Guard::Row;
    if (modes & kIndexedBufferZPrepass)
        return Guard::Ordinary;
    const auto pointed = [&](std::uint64_t address, std::uint32_t& value)
    {
        const auto overlaps = [address](std::uint64_t low, std::uint64_t high)
        {
            return address < high && low < address + 4;
        };
        return address <= UINT32_MAX - 3 && !(address & 3) && !reach.Overlaps(address, 4) && !overlaps(g, std::uint64_t{ g } + kUserPointerStackFootprints[0].deviceSpan) &&
               !overlaps(watch.cursor, watch.limit34) && read(static_cast<std::uint32_t>(address), value);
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
    std::uint32_t psOffset = 0, psFlags = 0, vsOffset = 0, vsFlags = 0, ps8 = 0, psC = 0, ps14 = 0, ps18 = 0, vs8 = 0, vsC = 0, vs14 = 0, codeBytes = 0;
    bool          linkage = false, inlineCopy = false;
    if (!pointed(ps + 0x40, psOffset) || !pointed(ps + 0x28, psFlags) || !pointed(vs + kIndexedBufferVertexFlagsOffset, vsFlags) || !pointed(vs + 0x380, vsOffset))
        return Guard::Extent;
    const auto mp = ps + psOffset + 0x28;
    const auto m0 = vs + vsOffset + 0x368;
    if (!pointed(mp + 8, ps8) || !pointed(m0 + 8, vs8))
        return Guard::Extent;
    std::uint32_t block = 0;
    if (watch.poolObject ? !span(std::uint64_t{ watch.poolObject } + 152, 8) : !read(g + 0x2A90, block) || !span(std::uint64_t{ block } + 4, 4))
        return Guard::Extent;
    if (fetchRow)
    {
        std::uint32_t decl = 0;
        if ((modes & kIndexedBufferFetchNoPatch))
            return Guard::Primary;
        if (!read(g + kIndexedBufferVertexDeclOffset, decl) || !pointed(m0 + 0xC, vsC) || !pointed(m0 + 0x14, vs14) || !pointed(mp + 0xC, psC) || !pointed(mp + 0x14, ps14) || !pointed(mp + 0x18, ps18))
            return Guard::Extent;
        linkage    = (vs14 ^ ps14) & 0x7FFFF;
        inlineCopy = linkage || (modes & kIndexedBufferFetchCommandBuffer);
        if (inlineRow && !inlineCopy)
            return Guard::Row;
        if (vertexFetch || !decl || (vsFlags & kIndexedBufferVertexNoPatch))
            return Guard::Primary;
        if (inlineCopy ? !pointed(m0 + 4, codeBytes) || codeBytes > 0xFFFFFFEB : !span(vs + kIndexedBufferFetchCacheOffset, 24) || !span(std::uint64_t{ decl } + kIndexedBufferDeclMaskOffset, 20))
            return Guard::Extent;
    }
    std::uint32_t a = 0, o = 0, e4c = 0, c0 = 0, c8 = 0;
    if (!read(g + 0x2934, a) || !read(g + 0x2940, o) || !read(g + 0x2E4C, e4c) || !read(g + 0x34C0, c0) || !read(g + 0x34C8, c8))
        return Guard::Extent;
    // 0x826ADE84 and 0x826ADFBC reach KeBugCheck.
    if (!c0 && ((psFlags | vsFlags) & 0x10))
        return Guard::Import;
    const std::uint32_t h = (modes >> 8) & 0xFF, k = (modes >> 16) & 0xFF;
    const auto          hiz = ComputeHizScalars(modes, a, o, e4c, ps8);
    const std::uint32_t y   = hiz.stored;
    const bool          u = hiz.u, z = hiz.z;
    if (y != o)
    {
        if (!root.writable(root.base, g + 0x2940, 4))
            return Guard::Extent;
        replay.hiz = y;
    }
    if (u && (k & 4) && (!c0 || c8 == 1))
        return Guard::HizEmit;
    if (z && !(k & 4))
        return Guard::HizPending;
    // 0x826ADEE4 sets G+0x2ABE bit 8 from this PS word.
    if (!(h & 8) && (ps8 & 0x70000000) > 0x10000000)
        return Guard::Sticky;
    auto          returned = watch.dirty[2] | 0x100;
    std::uint64_t records  = 0;
    if (fetchRow)
    {
        const auto listed = [&pointed](std::uint64_t header) -> std::optional<bool>
        {
            std::uint32_t offset = 0, length = 0, tuple = 0;
            if (!pointed(header + 0x14, offset))
                return std::nullopt;
            if (!offset)
                return false;
            if (!pointed(header + offset + 0x10, length) || header + offset + 0x14 + length > UINT32_MAX)
                return std::nullopt;
            if (!length)
                return false;
            if (!pointed(header + offset + 0x14, tuple))
                return std::nullopt;
            return (tuple & 0xFFFF) != 0;
        };
        const auto recordWords = [&pointed](std::uint64_t header, std::uint64_t codeBase) -> std::optional<std::uint64_t>
        {
            std::uint32_t code = 0, offset = 0, length = 0, tuple = 0, target = 0;
            if (!pointed(codeBase, code) || !pointed(header + 0x14, offset) || !pointed(header + offset + 0x10, length))
                return std::nullopt;
            const auto          first  = header + offset + 0x14;
            const std::uint64_t tuples = (std::uint64_t{ length } + 7) / 8;
            // The guest's 32-bit cursor would wrap below its end and keep emitting.
            if (first + 8 * tuples > UINT32_MAX)
                return std::nullopt;
            std::uint64_t counted = 0;
            for (std::uint64_t i = 0; i < tuples; ++i)
            {
                if (!pointed(first + 8 * i, tuple))
                    return std::nullopt;
                if (!(tuple & 0xFFFF))
                    break;
                if (!pointed(first + 8 * i + 4, target))
                    return std::nullopt;
                counted += 4;
            }
            return counted;
        };
        const auto psListed = listed(ps + 0x28);
        if (!psListed)
            return Guard::Extent;
        if (*psListed)
        {
            const auto counted = recordWords(ps + 0x28, ps + 0x18);
            if (!counted)
                return Guard::Extent;
            records += *counted;
        }
        std::uint32_t cacheStamp = 0, high = 0, low = 0, second = 0, secondLow = 0;
        const auto    stampAddress = vs + 0x40;
        const auto    allocator    = watch.poolObject ? std::uint64_t{ watch.poolObject } + 152 : std::uint64_t{ block } + 4;
        if (!read(g + 0x2A9C, cacheStamp) || !read(g + kIndexedBufferStreamOffset, high) || !read(g + kIndexedBufferStreamOffset + 4, low) ||
            !read(g + kIndexedBufferStreamOffset + 8, second) || !read(g + kIndexedBufferStreamOffset + 12, secondLow) ||
            !root.writable(root.base, g + 0x2920, 12) || !root.writable(root.base, g + kIndexedBufferStrideByteOffset, 16))
            return Guard::Extent;
        if (inlineCopy ? !root.writable(root.base, g + kIndexedBufferModeWord, 4) : !span(stampAddress, 4) || (stampAddress < allocator + (watch.poolObject ? 8 : 4) && allocator < stampAddress + 4) || !root.writable(root.base, static_cast<std::uint32_t>(stampAddress), 4))
            return Guard::Extent;
        const auto vsListed = listed(vs + 0x368);
        if (!vsListed)
            return Guard::Extent;
        if (*vsListed)
        {
            const auto counted = recordWords(vs + 0x368, vs + 0x20);
            if (!counted)
                return Guard::Extent;
            records += *counted;
        }
        returned |= 0x1C000;
        const auto first = (std::uint64_t{ high & 0x00FFFFFF } << 32) | low | (std::uint64_t{ (passedStride >> 2) & 0xFF } << 56);
        replay.fetch     = ShaderDirtyReplay{ ps18, first, (std::uint64_t{ second } << 32) | secondLow, vsC | psC, vs8 | ps8, static_cast<std::uint32_t>(stampAddress), cacheStamp };
        if (inlineCopy)
        {
            if (linkage)
                replay.fetch->shadow20 = LinkageFrameWord(vs8, vs14, ps14) | ps8;
            replay.fetch->inlineModes = (modes & ~kIndexedBufferFetchCommandBuffer) | (linkage ? kIndexedBufferFetchCommandBuffer : 0);
        }
    }
    if (mask & returned)
        return Guard::FreshMask;
    LowererWatch bounded = watch;
    bounded.dirty[2]     = returned & ~std::uint64_t{ kLowererDirtyShaderMask };
    bounded.mask         = 0;
    words                = LowererFlushWords(bounded) + records + (fetchRow ? 3 + (inlineCopy ? std::uint64_t{ codeBytes >> 2 } + 5 : 3) : 0);
    return std::nullopt;
}

std::optional<UserPointerFallback> ReservationVerdict(UserPointerWrapper wrapper, const PPCContext& ctx, const EntryStride& stride, const NativeDrawRootView& root, bool vertexFetch, DirtyReplay& replay) noexcept
{
    const auto g    = ctx.r3.u32;
    const auto read = [&root](std::uint32_t address, std::uint32_t& value)
    {
        return root.Read(address, value);
    };
    const auto& footprint = kUserPointerStackFootprints[static_cast<std::size_t>(wrapper)];
    StackReach  reach;
    if (StackReachRefuses(read, { ctx.r13.u32, ctx.r1.u32 }, footprint, g, reach) ||
        StackReachesPointee(read, reach, std::uint64_t{ g } + 0x34CC, 152, 8) ||
        StackReachesPointee(read, reach, std::uint64_t{ g } + 0x2A90, 4, 4))
        return UserPointerFallback::StackOverlap;
    LowererWatch watch;
    for (std::uint32_t i = 0; i < 5; ++i)
    {
        std::uint32_t high = 0, low = 0;
        if (!read(g + i * 8, high) || !read(g + i * 8 + 4, low))
            return UserPointerFallback::Unreadable;
        watch.dirty[i] = (std::uint64_t{ high } << 32) | low;
    }
    std::uint32_t high = 0, low = 0, modes = 0, passedStride = stride.value;
    if ((stride.inStack && !read(stride.value, passedStride)) ||
        !read(g + 0x28, high) || !read(g + 0x2C, low) || !read(g + 0x30, watch.cursor) ||
        !read(g + 0x34, watch.limit34) || !read(g + 0x38, watch.limit38) || !read(g + 0x2ABC, modes) ||
        !read(g + 0x2E38, watch.strideWord) || !read(g + 0x3198, watch.vertexShader) || !read(g + 0x31CC, watch.targetCount) ||
        !read(g + 0x33B0, watch.bracket) || !read(g + 0x34CC, watch.poolObject) ||
        !read(g + 0x3A44, watch.poolPos) || !read(g + 0x3A4C, watch.wrapPos) ||
        !read(g + 0x3A54, watch.poolUsed) || !read(g + 0x3A58, watch.poolThreshold))
        return UserPointerFallback::Unreadable;
    watch.mask = (std::uint64_t{ high } << 32) | low;
    if (watch.vertexShader && static_cast<std::uint8_t>(passedStride >> 2) != (watch.strideWord >> 24))
        watch.dirty[2] |= kIndexedBufferStrideDirty;
    // NonindexedUp clears G18 bit 0 before its flush groups (0x826A2BA8, g151).
    if (wrapper == UserPointerWrapper::NonindexedUp)
        watch.dirty[3] &= ~std::uint64_t{ 1 };
    // With no VS and only bit 0x80000 set in the shader dirty mask, ADD88 returns through 0x826AE5B8 without
    // allocating (g111:13039-13074). Keep AC8C8's original mask test.
    const auto maskedDirty = watch.mask & watch.dirty[2];
    if (!watch.vertexShader && (watch.dirty[2] & kLowererDirtyShaderMask) == kIndexedBufferStrideDirty)
        watch.dirty[2] &= ~std::uint64_t{ kIndexedBufferStrideDirty };
    watch.mask = 0;
    auto flush = LowererFlushWords(watch);
    if (maskedDirty && flush != UINT64_MAX)
        flush = watch.targetCount > kRingMaxTargetCount ? UINT64_MAX : flush + RingWordsAc8c8(watch.targetCount);
    if (modes & 0x00200000)
        return refuseReservation(wrapper, UserPointerReservation::AllocatorFailed);
    if (flush == UINT64_MAX)
    {
        if (!(static_cast<std::uint32_t>(watch.dirty[2]) & kLowererDirtyShaderMask))
            return refuseReservation(wrapper, UserPointerReservation::FlushTargetCount);
        noteFlushDirty(wrapper, watch.dirty);
        if (const auto guard = shaderDirtyGuard(g, read, root, reach, watch, (std::uint64_t{ high } << 32) | low, modes, passedStride, vertexFetch, flush, replay))
        {
            noteDirtyGuard(wrapper, *guard);
            if (*guard == UserPointerDirtyGuard::Primary)
                noteFetchRoute(wrapper, root, g, stride);
            return refuseReservation(wrapper, UserPointerReservation::FlushShaderDirty);
        }
        return reservationAfterFlush(wrapper, ctx, read, watch, modes, passedStride, flush, false);
    }
    return reservationAfterFlush(wrapper, ctx, read, watch, modes, passedStride, flush, false);
}

} // namespace

bool UserPointerConsumeRequested() noexcept
{
    return RingStubsPublished() && REXCVAR_GET(native_consume_user_pointer);
}

bool UserPointerTiledConsumeRequested() noexcept
{
    return REXCVAR_GET(native_consume_user_pointer_tiled);
}

bool UserPointerDirtyConsumeRequested() noexcept
{
    return REXCVAR_GET(native_consume_user_pointer_dirty);
}

EntryStride UserPointerEntryStride(UserPointerWrapper wrapper, const PPCContext& ctx) noexcept
{
    if (wrapper == UserPointerWrapper::IndexedUp)
        return { true, ctx.r1.u32 + kIndexedUpStrideSlot };
    return { false, ctx.r7.u32 };
}

std::optional<UserPointerFallback> UserPointerConsumeVerdict(UserPointerWrapper wrapper, const NativeDrawScope& scope, std::uint32_t graphics, const EntryStride& stride, bool diagnostics, bool* tiled, bool* dirty, bool* vertexFetch) noexcept
{
    if (tiled)
        *tiled = false;
    if (dirty)
        *dirty = false;
    if (vertexFetch)
        *vertexFetch = false;
    NativeDrawRootView root;
    ConsumeShape       shape;
    if (const auto fallback = ConsumeStateVerdict(scope, graphics, UserPointerTiledConsumeRequested(), UserPointerDirtyConsumeRequested(), DirtyVertexFetchConsumeRequested(), true, {}, &stride, { scope.EntryPcr(), scope.EntryStack() }, kUserPointerStackFootprints[static_cast<std::size_t>(wrapper)], {}, root, shape))
        return fallback;
    if (diagnostics)
        return UserPointerFallback::Diagnostics;
    if (tiled)
        *tiled = shape.tiled;
    if (dirty)
        *dirty = shape.dirty;
    if (vertexFetch)
        *vertexFetch = shape.vertexFetch;
    return std::nullopt;
}

bool ConsumeUserPointer(UserPointerWrapper wrapper, const NativeDrawScope& scope, const PPCContext& ctx, bool diagnostics) noexcept
{
    const auto entry = wrapper == UserPointerWrapper::IndexedUp ? CensusEntry::IndexedUp : CensusEntry::NonindexedUp;
    if (!UserPointerConsumeRequested()) [[likely]]
    {
        CountCensusOriginal(entry, CensusCause::Off);
        return false;
    }
    const RingStubLease lease;
    if (!lease) [[unlikely]]
    {
        CountCensusOriginal(entry, CensusCause::Lease);
        return false;
    }
    const NativeDrawPageScope  pages;
    bool                       tiled = false, dirty = false, vertexFetch = false;
    const auto                 stride  = UserPointerEntryStride(wrapper, ctx);
    auto                       verdict = UserPointerConsumeVerdict(wrapper, scope, ctx.r3.u32, stride, diagnostics, &tiled, &dirty, &vertexFetch);
    const auto                 root    = CurrentNativeDrawRoot();
    const DirtyClearProofGuard proofGuard(root);
    if (!verdict && !PreflightDrawDirtyClear(root, ctx.r3.u32))
        verdict = UserPointerFallback::Unreadable;
    DirtyReplay replay;
    if (!verdict)
        verdict = ReservationVerdict(wrapper, ctx, stride, root, vertexFetch, replay);
    if (!verdict)
    {
        NoteNativeDrawConsumedChild(scope);
        noteConsumed(wrapper, tiled, dirty, vertexFetch);
        if (vertexFetch)
            NoteVertexFetchConsume(ctx.r3.u32, &stride);
        const auto g        = ctx.r3.u32;
        const bool owned    = OwnedStateEnabled();
        const auto ownedSet = [&](std::uint32_t offset, std::uint32_t value)
        {
            OwnedStoreWord(owned, g, g + offset, OwnedSite::UiReplay, [&]
                           {
                               return root.write(root.base, g + offset, value);
                           });
        };
        if (replay.hiz)
            ownedSet(0x2940, *replay.hiz);
        if (replay.fetch)
        {
            const auto cacheStride = [&](std::uint32_t offset, std::uint64_t value)
            {
                root.write(root.base, g + kIndexedBufferStrideByteOffset + offset, static_cast<std::uint32_t>(value >> 32));
                root.write(root.base, g + kIndexedBufferStrideByteOffset + offset + 4, static_cast<std::uint32_t>(value));
            };
            ownedSet(0x2928, replay.fetch->shadow28);
            if (replay.fetch->inlineModes)
            {
                root.write(root.base, g + kIndexedBufferModeWord, *replay.fetch->inlineModes);
                cacheStride(8, replay.fetch->second);
                cacheStride(0, replay.fetch->first);
            }
            else
            {
                cacheStride(0, replay.fetch->first);
                cacheStride(8, replay.fetch->second);
            }
            ownedSet(0x2924, replay.fetch->shadow24);
            ownedSet(0x2920, replay.fetch->shadow20);
            if (!replay.fetch->inlineModes)
                root.write(root.base, replay.fetch->stampAddress, replay.fetch->stamp);
        }
        ReplayDrawDirtyClear(root, ctx.r3.u32, true);
        CountCensusConsumed(entry);
        return true;
    }
    noteFallback(wrapper, *verdict);
    if (*verdict == UserPointerFallback::DirtyVertexFetch)
        noteFetchRoute(wrapper, root, ctx.r3.u32, stride);
    CountCensusOriginal(entry, CensusCause::Refused);
    return false;
}

#if REREVVED_DEVELOPER
UserPointerConsumeCounts TakeUserPointerConsumeCounts() noexcept
{
    UserPointerConsumeCounts counts;
    for (std::size_t wrapper = 0; wrapper < kUserPointerWrapperCount; ++wrapper)
    {
        for (std::size_t subset = 0; subset < 8; ++subset)
        {
            const auto taken = consumedCounts[wrapper * 8 + subset].exchange(0, std::memory_order_relaxed);
            counts.consumed[wrapper] += taken;
            if (subset & 1)
                counts.consumedTiled += taken;
            if (subset & 2)
                counts.consumedDirty += taken;
            if (subset & 4)
                counts.consumedDirtyVertexFetch += taken;
        }
        for (std::size_t i = 0; i < kIndexedBufferFallbackCount; ++i)
            counts.fallback[wrapper][i] = fallbackCounts[wrapper][i].exchange(0, std::memory_order_relaxed);
        for (std::size_t i = 0; i < kUserPointerReservationCount; ++i)
            counts.reservation[wrapper][i] = reservationCounts[wrapper][i].exchange(0, std::memory_order_relaxed);
        for (std::size_t i = 0; i < counts.flushDirtyBits[wrapper].size(); ++i)
            counts.flushDirtyBits[wrapper][i] = flushDirtyBitCounts[wrapper][i].exchange(0, std::memory_order_relaxed);
        counts.flushDirtyExact[wrapper] = flushDirtyExactCounts[wrapper].exchange(0, std::memory_order_relaxed);
        for (std::size_t i = 0; i < kUserPointerDirtyGuardCount; ++i)
            counts.dirtyGuard[wrapper][i] = dirtyGuardCounts[wrapper][i].exchange(0, std::memory_order_relaxed);
        for (std::size_t i = 0; i < kFetchRouteCount; ++i)
            counts.fetchRoute[wrapper][i] = fetchRouteCounts[wrapper][i].exchange(0, std::memory_order_relaxed);
    }
    return counts;
}

std::string FormatUserPointerConsumeCounts(const UserPointerConsumeCounts& counts)
{
    std::string fields;
    for (std::size_t wrapper = 0; wrapper < kUserPointerWrapperCount; ++wrapper)
        fields += std::format(" draw_consumed_{}={}", kUserPointerWrapperNames[wrapper], counts.consumed[wrapper]);
    fields += std::format(" draw_consumed_user_pointer_tiled={} draw_consumed_user_pointer_dirty={} draw_consumed_user_pointer_dirty_vertex_fetch={}",
                          counts.consumedTiled,
                          counts.consumedDirty,
                          counts.consumedDirtyVertexFetch);
    for (std::size_t wrapper = 0; wrapper < kUserPointerWrapperCount; ++wrapper)
        for (std::size_t i = 0; i < kIndexedBufferFallbackCount; ++i)
            if (counts.fallback[wrapper][i])
                fields += std::format(" draw_fallback_{}_{}={}", kUserPointerWrapperNames[wrapper], kIndexedBufferFallbackNames[i], counts.fallback[wrapper][i]);
    for (std::size_t wrapper = 0; wrapper < kUserPointerWrapperCount; ++wrapper)
        for (std::size_t i = 0; i < kUserPointerReservationCount; ++i)
            if (counts.reservation[wrapper][i])
                fields += std::format(" draw_reservation_{}_{}={}", kUserPointerWrapperNames[wrapper], kUserPointerReservationNames[i], counts.reservation[wrapper][i]);
    for (std::size_t wrapper = 0; wrapper < kUserPointerWrapperCount; ++wrapper)
    {
        for (std::size_t i = 0; i < counts.flushDirtyBits[wrapper].size(); ++i)
            if (counts.flushDirtyBits[wrapper][i])
                fields += std::format(" draw_flush_dirty_{}_{:x}={}", kUserPointerWrapperNames[wrapper], i << 17, counts.flushDirtyBits[wrapper][i]);
        if (counts.flushDirtyExact[wrapper])
            fields += std::format(" draw_flush_dirty_{}_exact_80000={}", kUserPointerWrapperNames[wrapper], counts.flushDirtyExact[wrapper]);
        for (std::size_t i = 0; i < kUserPointerDirtyGuardCount; ++i)
            if (counts.dirtyGuard[wrapper][i])
                fields += std::format(" draw_dirty_guard_{}_{}={}", kUserPointerWrapperNames[wrapper], kUserPointerDirtyGuardNames[i], counts.dirtyGuard[wrapper][i]);
        for (std::size_t i = 0; i < kFetchRouteCount; ++i)
            if (counts.fetchRoute[wrapper][i])
                fields += std::format(" draw_fetch_route_{}_{}={}", kUserPointerWrapperNames[wrapper], kFetchRouteNames[i], counts.fetchRoute[wrapper][i]);
    }
    return fields;
}
#endif

} // namespace rerevved::gpu::guest_d3d
