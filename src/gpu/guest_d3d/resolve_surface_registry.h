#pragma once

#include "gpu/d3d12/native_render_frame.h"
#include "gpu/guest_d3d/guest_resolve_encoder.h"
#include "gpu/guest_d3d/guest_resource_observers.h"
#include "gpu/guest_d3d/scene_input_epoch.h"
#include "gpu/guest_d3d/solid_draw_adapter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

// Resolve-mark texture IDs lie above fixed IDs and below graph IDs (1 << 62); renderer store keys lie
// above legacy resolve keys ((destBase << 32)|mark). These are separate namespaces.
inline constexpr std::uint64_t kResolveSurfaceTextureBase = std::uint64_t(3) << 60;
inline constexpr std::uint64_t kResolveSurfaceTextureEnd  = std::uint64_t(1) << 62;
inline constexpr std::uint64_t kResolveSurfaceKeyTag      = std::uint64_t(1) << 63;

constexpr std::uint64_t ResolveSurfaceTexture(std::uint64_t mark) noexcept
{
    return kResolveSurfaceTextureBase + mark;
}

constexpr std::uint64_t ResolveSurfaceKey(std::uint64_t mark) noexcept
{
    return kResolveSurfaceKeyTag | mark;
}

constexpr bool IsResolveSurfaceTexture(std::uint64_t id) noexcept
{
    return id >= kResolveSurfaceTextureBase && id < kResolveSurfaceTextureEnd;
}

inline constexpr std::uint64_t kResolveSurfaceDepthTag    = std::uint64_t(1) << 59;
inline constexpr std::uint64_t kResolveSurfaceDepthKeyTag = std::uint64_t(1) << 62;

constexpr std::uint64_t ResolveSurfaceDepthTexture(std::uint64_t mark) noexcept
{
    return ResolveSurfaceTexture(mark) | kResolveSurfaceDepthTag;
}

constexpr std::uint64_t ResolveSurfaceDepthKey(std::uint64_t mark) noexcept
{
    return ResolveSurfaceKey(mark) | kResolveSurfaceDepthKeyTag;
}

inline constexpr std::size_t kResolveSurfaceFormConditions = 14;

// Resolve fetch/storage view map; sampler bits are ignored. Returns kResolveSurfaceFormConditions or
// the first failed condition. Fetch word 1 holds the low six format bits and page base (RVA-F-0126);
// k_24_8 converts through convertDepthUnorm (native_texture_upload.cpp) to an RRRR host view.
inline std::size_t ResolveSurfaceForm(const std::array<std::uint32_t, 6>& fetch, const GuestResolveCopy& copy, NativeGuestWordPacking packing, NativeResolvedTexture& texture)
{
    constexpr std::uint32_t kPhysicalPages = 0x1FFFF000U;
    const auto&             dest           = copy.destFetch;
    const auto              format         = fetch[1] & 0x3F;
    // Lane k moves to k ^ kLaneMask[mode]: 8in16 swaps bytes in halves, 8in32 reverses them, 16in32 swaps halves.
    constexpr std::array<std::uint8_t, 4>        kLaneMask{ 0, 1, 3, 2 };
    const auto                                   lanes   = static_cast<std::uint8_t>(kLaneMask[copy.destInfo & 3] ^ kLaneMask[(fetch[1] >> 6) & 3]);
    const bool                                   swapped = copy.destInfo & (1U << 24);
    const bool                                   fields  = swapped && packing == NativeGuestWordPacking::Color2101010;
    const bool                                   bytes   = swapped && !fields && packing != NativeGuestWordPacking::Depth24Stencil8;
    const bool                                   words   = packing != NativeGuestWordPacking::None;
    std::optional<NativeDrawReplayTextureFormat> view;
    if (format == 6 && !fields)
        view = NativeDrawReplayTextureFormat::Rgba8;
    else if (format == 54 && words && !bytes)
        view = NativeDrawReplayTextureFormat::Rgb10a2;
    else if (format == 31 && words && !fields && !bytes)
        view = NativeDrawReplayTextureFormat::Rg16Float;
    else if (format == 22 && packing == NativeGuestWordPacking::Depth24Stencil8)
        view = NativeDrawReplayTextureFormat::R32Float;
    const bool                                                laneView = view == NativeDrawReplayTextureFormat::Rgba8 || lanes == 0 || (view == NativeDrawReplayTextureFormat::Rg16Float && lanes == 2);
    const auto                                                sizeMax  = static_cast<std::uint32_t>(std::bit_width(std::max(fetch[2] & 8191, (fetch[2] >> 13) & 8191) + 1) - 1);
    const bool                                                mipPage  = ((fetch[5] >> 12) & 0x1FFFF) != 0;
    const auto                                                lowest   = mipPage ? std::min((fetch[4] >> 2) & 15, sizeMax) : 0;
    const auto                                                highest  = mipPage ? std::max(std::min((fetch[4] >> 6) & 15, sizeMax), lowest) : 0;
    const std::array<bool, kResolveSurfaceFormConditions - 1> refused{
        !view,
        (fetch[0] & 3) != 2,
        (fetch[1] & kPhysicalPages) != (copy.destBase & kPhysicalPages),
        (copy.destInfo & 7) > 3 || !laneView,
        (fetch[0] >> 22) != (dest[0] >> 22),
        (fetch[2] & 0x3FFFFFFU) != (dest[2] & 0x3FFFFFFU),
        (fetch[2] >> 26) || (fetch[1] & 0x400),
        ((fetch[5] >> 9) & 3) != 1,
        // Float formats share signed and unsigned host views; biased and gamma signs, and integer number
        // formats of normalized ones, need conversions (DecodeNativeTexture).
        view == NativeDrawReplayTextureFormat::Rg16Float ? (((fetch[0] >> 2) & 0xAA) != 0) : ((fetch[0] & 0x3FC) || (fetch[3] & 1)),
        ((fetch[3] >> 13) & 63) != 0,
        lowest != 0 || (highest != 0 && view != NativeDrawReplayTextureFormat::R32Float),
        (fetch[5] & 4) != 0,
        (fetch[5] & 0x800) != (dest[5] & 0x800),
    };
    if (const auto first = std::find(refused.begin(), refused.end(), true); first != refused.end())
        return static_cast<std::size_t>(first - refused.begin());
    texture.layout = { (fetch[2] & 8191) + 1, ((fetch[2] >> 13) & 8191) + 1, *view, 1, NativeDrawReplayTextureDimension::Texture2D };
    constexpr std::array<std::uint8_t, 4> kSwapped{ 2, 1, 0, 3 }, kRgGG{ 0, 1, 1, 1 };
    for (std::size_t i = 0; i < texture.swizzle.size(); ++i)
    {
        const auto selector = static_cast<std::uint8_t>((fetch[3] >> (1 + 3 * i)) & 7);
        if (selector > 5)
            return kResolveSurfaceFormConditions - 1;
        if (selector >= 4)
            texture.swizzle[i] = selector;
        else if (*view == NativeDrawReplayTextureFormat::R32Float)
            texture.swizzle[i] = 0;
        else if (*view == NativeDrawReplayTextureFormat::Rg16Float)
            texture.swizzle[i] = static_cast<std::uint8_t>(kRgGG[selector] ^ (lanes >> 1));
        else if (*view == NativeDrawReplayTextureFormat::Rgba8)
            texture.swizzle[i] = bytes ? kSwapped[selector ^ lanes] : static_cast<std::uint8_t>(selector ^ lanes);
        else
            texture.swizzle[i] = fields ? kSwapped[selector] : selector;
    }
    return kResolveSurfaceFormConditions;
}

struct ResolveSurfaceFormPair
{
    std::uint32_t          copyFormat = 0, copyEndian = 0, swapped = 0, width = 0, height = 0, pitch = 0, tiled = 0, packedMips = 0;
    NativeGuestWordPacking packing     = NativeGuestWordPacking::None;
    std::uint32_t          fetchFormat = 0, fetchType = 0, fetchEndian = 0, fetchWidth = 0, fetchHeight = 0, fetchPitch = 0, fetchTiled = 0, offset = 0;
    std::uint32_t          stacking = 0, dimension = 0, signs = 0, numberFormat = 0, swizzle = 0, expAdjust = 0, mips = 0, mipPage = 0, border = 0, fetchPackedMips = 0;
    std::size_t            condition = 0;

    friend auto operator<=>(const ResolveSurfaceFormPair&, const ResolveSurfaceFormPair&) = default;

    static ResolveSurfaceFormPair Of(const std::array<std::uint32_t, 6>& fetch, const GuestResolveCopy& copy, NativeGuestWordPacking packing, std::size_t condition)
    {
        ResolveSurfaceFormPair pair;
        pair.copyFormat      = (copy.destInfo >> 7) & 0x3F;
        pair.copyEndian      = copy.destInfo & 7;
        pair.swapped         = (copy.destInfo >> 24) & 1;
        pair.width           = (copy.destFetch[2] & 8191) + 1;
        pair.height          = ((copy.destFetch[2] >> 13) & 8191) + 1;
        pair.pitch           = (copy.destFetch[0] >> 22) & 0x1FF;
        pair.tiled           = copy.destFetch[0] >> 31;
        pair.packedMips      = (copy.destFetch[5] >> 11) & 1;
        pair.packing         = packing;
        pair.fetchFormat     = fetch[1] & 0x3F;
        pair.fetchType       = fetch[0] & 3;
        pair.fetchEndian     = (fetch[1] >> 6) & 3;
        pair.fetchWidth      = (fetch[2] & 8191) + 1;
        pair.fetchHeight     = ((fetch[2] >> 13) & 8191) + 1;
        pair.fetchPitch      = (fetch[0] >> 22) & 0x1FF;
        pair.fetchTiled      = fetch[0] >> 31;
        pair.stacking        = (fetch[2] >> 26) | (((fetch[1] >> 10) & 1) << 6);
        pair.offset          = (fetch[1] & 0x1FFFF000U) - (copy.destBase & 0x1FFFF000U);
        pair.dimension       = (fetch[5] >> 9) & 3;
        pair.signs           = (fetch[0] >> 2) & 0xFF;
        pair.numberFormat    = fetch[3] & 1;
        pair.swizzle         = (fetch[3] >> 1) & 0xFFF;
        pair.expAdjust       = (fetch[3] >> 13) & 63;
        pair.mips            = (fetch[4] >> 2) & 0xFF;
        pair.mipPage         = (fetch[5] >> 12) & 0x1FFFF;
        pair.border          = (fetch[5] >> 2) & 1;
        pair.fetchPackedMips = (fetch[5] >> 11) & 1;
        pair.condition       = condition;
        return pair;
    }

    std::string Describe(std::span<const char* const> conditions) const
    {
        static constexpr std::array<const char*, 5> kPackings{ "none", "color8888", "color2101010", "depth24stencil8", "float16x2" };
        const auto                                  packingIndex = static_cast<std::size_t>(packing);
        return std::format("resolve format={} endian={} swap={} packing={} size={}x{} pitch={} tiled={} packed_mips={} "
                           "fetch format={} type={} endian={} size={}x{} pitch={} tiled={} offset={:#x} stacking={:#x} dimension={} signs={:#04x} "
                           "number={} swizzle={:#05x} exp={} mips={:#04x} mip_page={:#x} border={} packed_mips={} refused={}",
                           copyFormat,
                           copyEndian,
                           swapped,
                           packingIndex < kPackings.size() ? kPackings[packingIndex] : "?",
                           width,
                           height,
                           pitch,
                           tiled,
                           packedMips,
                           fetchFormat,
                           fetchType,
                           fetchEndian,
                           fetchWidth,
                           fetchHeight,
                           fetchPitch,
                           fetchTiled,
                           offset,
                           stacking,
                           dimension,
                           signs,
                           numberFormat,
                           swizzle,
                           expAdjust,
                           mips,
                           mipPage,
                           border,
                           fetchPackedMips,
                           condition < conditions.size() ? conditions[condition] : "?");
    }
};

struct ResolveSurfaceRecord
{
    std::uint64_t          mark = 0;
    GuestResolveCopy       copy;
    std::uint64_t          destEnd     = 0;
    NativeGuestWordPacking packing     = NativeGuestWordPacking::None;
    bool                   staged      = false;
    std::uint64_t          watchedFrom = 0;
};

enum class ResolveSurfaceState : std::uint8_t
{
    Host,
    Both,
};

struct ResolveSurfaceBinding
{
    NativeResolvedTexture texture;
    std::uint64_t         mark = 0, version = 0;
};

using ResolveSurfaceLookup = std::variant<ResolveSurfaceBinding, NativeResolvedTextureMiss>;

struct ResolveSurfaceCounts
{
    std::uint64_t hits = 0, misses = 0, overlaps = 0, unlockedWrites = 0, refused = 0, entries = 0;
    std::uint64_t droppedCovered = 0;
    std::uint64_t owedDropped = 0, owed = 0;
    std::uint64_t missForm = 0, missCoverage = 0, missUnmodeled = 0, missPending = 0;
    std::uint64_t depthViews    = 0;
    std::uint64_t submits       = 0;
    std::uint64_t lockReadbacks = 0, flushes = 0, heldBytes = 0;
};

enum class ResolveSurfaceHold : std::uint8_t
{
    Write,  // no live entry holds the mark: the image lands now
    Hold,   // a live entry's tile with no open lock over it: it stays on the host
    Locked, // a live entry's tile under an open lock: it lands now, as the lock's readback
};

using ResolveSurfaceLockRanges = std::array<std::pair<std::uint64_t, std::uint64_t>, 2>;

inline std::string FormatResolveSurfaceCounts(const ResolveSurfaceCounts& counts)
{
    return std::format(" surface_hits={} surface_misses={} surface_miss_form={} surface_miss_coverage={} surface_miss_unmodeled={} surface_miss_pending={} surface_overlaps={} surface_dropped_covered={} surface_owed_dropped={} surface_owed={} surface_unlocked_writes={} surface_refused={} surface_entries={} surface_depth_views={} surface_submits={} lock_readbacks={} surface_flushes={} surface_readback_mb={:.1f}",
                       counts.hits,
                       counts.misses,
                       counts.missForm,
                       counts.missCoverage,
                       counts.missUnmodeled,
                       counts.missPending,
                       counts.overlaps,
                       counts.droppedCovered,
                       counts.owedDropped,
                       counts.owed,
                       counts.unlockedWrites,
                       counts.refused,
                       counts.entries,
                       counts.depthViews,
                       counts.submits,
                       counts.lockReadbacks,
                       counts.flushes,
                       double(counts.heldBytes) / double(1 << 20));
}

// Off-screen physical-range host versions outlive epochs/chains. Covering
// resolve supersedes, other overlap ends old entry. Pending bracket tiles
// assemble in resolve order, later rect wins; publish at bracket end.
class ResolveSurfaceRegistry
{
public:
    // Live destinations beyond this are refused, not evicted; the refused resolve ends the entries it overlaps.
    static constexpr std::size_t kEntries        = 64;
    static constexpr std::size_t kTiles          = 64;
    static constexpr std::size_t kLocks          = 1024;
    static constexpr std::size_t kFormPairs      = 256;
    static constexpr std::size_t kDepthConsumers = 64;
    static constexpr std::size_t kOwed           = 64;

    ResolveSurfaceRegistry() noexcept
    : serial(nextSerial())
    {
    }

    struct EntryView
    {
        std::uint64_t       version   = 0;
        ResolveSurfaceState state     = ResolveSurfaceState::Host;
        bool                committed = false, admitted = false;
        // The assembled destination's size; 0 when the resolve's own texture
        // is the surface.
        std::uint32_t width = 0, height = 0;
    };

    void Record(const ResolveSurfaceRecord& record)
    {
        std::lock_guard lock(mutex);
        Moved           moved;
        const Tile      tile{ record };
        const auto      begin = std::uint64_t(record.copy.destBase), end = begin + (record.destEnd - record.copy.destBase);
        const auto      pending = std::find_if(entries.begin(), entries.end(), [&](const Entry& entry)
                                               {
                                              return !entry.committed && overlaps(entry, begin, end);
                                               });
        if (pending != entries.end() && record.staged && pending->width && sameDestination(pending->record, record) && fits(*pending, tile))
        {
            if (pending->tiles.size() >= kTiles)
            {
                refusedCount.fetch_add(1, std::memory_order_relaxed);
                endWhere(moved, [&](const Entry& entry)
                         {
                             return overlaps(entry, begin, end);
                         });
                return;
            }
            moved.Begin(*pending);
            pending->tiles.push_back(tile);
            pending->admitted = false;
            pending->state    = ResolveSurfaceState::Host;
            pending->complete = writes(*pending, 0, 0, pending->width, pending->height);
            return;
        }
        endWhere(
            moved,
            [&](const Entry& entry)
            {
                if (entry.committed || !overlaps(entry, begin, end))
                    return false;
                overlapCount.fetch_add(1, std::memory_order_relaxed);
                return true;
            },
            { begin, end });
        if (entries.size() >= kEntries)
        {
            refusedCount.fetch_add(1, std::memory_order_relaxed);
            endWhere(moved, [&](const Entry& entry)
                     {
                         return overlaps(entry, begin, end);
                     });
            return;
        }
        Entry entry{ record };
        entry.tiles.push_back(tile);
        if (const auto& dest = record.copy.destFetch; record.staged && (dest[0] & 3) == 2)
        {
            entry.width  = (dest[2] & 8191) + 1;
            entry.height = ((dest[2] >> 13) & 8191) + 1;
            if (!fits(entry, tile))
                entry.width = entry.height = 0;
            entry.complete = entry.width && writes(entry, 0, 0, entry.width, entry.height);
        }
        moved.Begin(entry);
        entries.push_back(std::move(entry));
        if (!record.staged)
            commit(moved, record.mark);
    }

    // Pending versions take effect, so a draw inside the bracket bound the versions before it opened.
    void CommitTiles()
    {
        std::lock_guard            lock(mutex);
        Moved                      moved;
        std::vector<std::uint64_t> pending;
        for (const auto& entry : entries)
            if (!entry.committed)
                pending.push_back(entry.record.mark);
        for (const auto mark : pending)
            commit(moved, mark);
    }

    void Admit(std::uint64_t mark, NativeRenderFrameTexture stored)
    {
        std::lock_guard lock(mutex);
        Moved           moved;
        auto*           entry = live(mark);
        if (entry)
            moved.Begin(*entry);
        if (!entry)
            for (auto& ended : retiring)
                if (tileOf(ended, mark))
                {
                    entry = &ended;
                    break;
                }
        if (!entry)
            return;
        tileOf(*entry, mark)->admitted = true;
        if (entry->width)
        {
            stored.id            = ResolveSurfaceTexture(entry->record.mark);
            stored.persistentKey = ResolveSurfaceKey(entry->record.mark);
            stored.width         = entry->width;
            stored.height        = entry->height;
        }
        entry->stored   = stored;
        entry->admitted = std::all_of(entry->tiles.begin(), entry->tiles.end(), [](const Tile& tile)
                                      {
                                          return tile.admitted;
                                      });
    }

    void Landed(std::uint64_t mark)
    {
        std::lock_guard lock(mutex);
        forgetOwed(mark);
        auto* entry = live(mark);
        if (!entry)
            return;
        tileOf(*entry, mark)->landed = true;
        entry->state                 = std::all_of(entry->tiles.begin(), entry->tiles.end(), [](const Tile& tile)
                                                   {
                                       return tile.landed;
                                                   })
                                           ? ResolveSurfaceState::Both
                                           : ResolveSurfaceState::Host;
    }

    void Overwritten(std::uint64_t begin, std::uint64_t end, bool owe = true)
    {
        std::lock_guard lock(mutex);
        Moved           moved;
        const auto      over = [&](const Entry& entry)
        {
            return overlaps(entry, begin, end);
        };
        endOwed(over, owe ? Ending::OwedNow : Ending::Dropped);
        endWhere(moved, over, {}, owe ? Ending::OwedNow : Ending::Dropped);
    }

    void Freed(std::uint64_t begin, std::uint64_t end)
    {
        Overwritten(begin, end, false);
    }

    // A skipped image leaves old guest bytes, ending its entry; a pending version may still land other
    // tiles, so older entries over that range end now.
    void Skipped(std::uint64_t mark)
    {
        std::lock_guard lock(mutex);
        Moved           moved;
        forgetOwed(mark);
        if (auto* entry = live(mark))
            tileOf(*entry, mark)->skipped = true;
        endWhere(moved, [&](const Entry& entry)
                 {
                     return std::any_of(entry.tiles.begin(), entry.tiles.end(), [&](const Tile& tile)
                                        {
                                            return tile.record.mark == mark;
                                        });
                 });
    }

    struct Endings
    {
        std::vector<std::uint64_t> owed, dropped;
    };

    Endings TakeEndings()
    {
        std::lock_guard lock(mutex);
        return std::exchange(endings, {});
    }

    std::vector<std::uint64_t> PendingDrops() const
    {
        std::lock_guard lock(mutex);
        return endings.dropped;
    }

    ResolveSurfaceHold Holds(std::uint64_t mark) const
    {
        std::lock_guard lock(mutex);
        for (const auto* list : { &entries, &owed })
            for (const auto& entry : *list)
                for (const auto& tile : entry.tiles)
                    if (tile.record.mark == mark)
                        return lockedAny(entry) ? ResolveSurfaceHold::Locked : ResolveSurfaceHold::Hold;
        return ResolveSurfaceHold::Write;
    }

    std::vector<std::uint64_t> LockedMarks(const ResolveSurfaceLockRanges& ranges) const
    {
        std::lock_guard            lock(mutex);
        std::vector<std::uint64_t> marks;
        for (const auto* list : { &entries, &owed })
            for (const auto& entry : *list)
                if (std::any_of(ranges.begin(), ranges.end(), [&](const auto& range)
                                {
                                    return range.first < range.second && overlaps(entry, range.first, range.second);
                                }))
                    for (const auto& tile : entry.tiles)
                        marks.push_back(tile.record.mark);
        return marks;
    }

    void SetSettle(std::function<void(const ResolveSurfaceLockRanges*)> owner)
    {
        std::lock_guard serialized(settleMutex);
        settle = std::move(owner);
        std::lock_guard lock(mutex);
        trackEndings = settle != nullptr;
        if (!trackEndings)
        {
            endings = {};
            owed.clear();
        }
    }

    // Runs the owner, serialized; call without the owner's locks.
    void Settle(const ResolveSurfaceLockRanges* locked = nullptr)
    {
        std::lock_guard serialized(settleMutex);
        if (settle)
            settle(locked);
    }

    void CountLockReadbacks(std::uint64_t images) noexcept
    {
        lockReadbacks.fetch_add(images, std::memory_order_relaxed);
    }

    void CountFlushes(std::uint64_t images) noexcept
    {
        flushes.fetch_add(images, std::memory_order_relaxed);
    }

    void SetHeldBytes(std::uint64_t bytes) noexcept
    {
        heldBytes.store(bytes, std::memory_order_relaxed);
    }

    void Locked(std::uint32_t object, const ResolveSurfaceLockRanges& ranges, bool write)
    {
        std::lock_guard lock(mutex);
        auto&           open = locks[object];
        if (!open.depth)
        {
            open.ranges = ranges;
            open.order  = ++lockOrder;
        }
        ++open.depth;
        open.write |= write;
        if (locks.size() > kLocks)
        {
            const auto oldest = std::min_element(locks.begin(), locks.end(), [](const auto& left, const auto& right)
                                                 {
                                                     return left.second.order < right.second.order;
                                                 });
            locks.erase(oldest);
        }
    }

    void Unlocked(std::uint32_t object)
    {
        std::lock_guard lock(mutex);
        Moved           moved;
        const auto      found = locks.find(object);
        if (found == locks.end() || --found->second.depth)
            return;
        const auto open = found->second;
        locks.erase(found);
        const auto ended = [&](const Entry& entry)
        {
            bool hit = false;
            for (const auto& [begin, end] : open.ranges)
                hit |= begin < end && overlaps(entry, begin, end);
            return hit && (open.write || entry.endAtUnlock);
        };
        endWhere(moved, ended);
    }

    void Written(std::uint64_t begin, std::uint64_t end, std::uint64_t number)
    {
        std::lock_guard lock(mutex);
        Moved           moved;
        for (auto& entry : entries)
            if (overlaps(entry, begin, end) && number > entry.record.watchedFrom && writeLocked(entry))
                entry.endAtUnlock = true;
        // The notice precedes the store, so a later write of the image would overwrite it: the images drop.
        // Owed tiles under an open write lock landed when it opened, or land when taken.
        endOwed(
            [&](const Entry& entry)
            {
                return overlaps(entry, begin, end) && number > entry.record.watchedFrom && !writeLocked(entry);
            },
            Ending::Dropped);
        endWhere(
            moved,
            [&](const Entry& entry)
            {
                if (!overlaps(entry, begin, end) || number <= entry.record.watchedFrom || entry.endAtUnlock)
                    return false;
                unlockedWrites.fetch_add(1, std::memory_order_relaxed);
                return true;
            },
            {},
            Ending::Dropped);
    }

    // Finds the committed fetch-base holder that passes the view rule; `pending` flags a pending-only
    // holder. `unsubmitted` is the newest unadmitted mark; `reserved`, when given, also binds an
    // unadmitted single-tile entry (with `assembled`, an assembled entry) and names its mark.
    std::optional<ResolveSurfaceLookup> Find(const std::array<std::uint32_t, 6>& fetch, bool castable, std::size_t* formRefusal = nullptr, ResolveSurfaceFormPair* pair = nullptr, bool* pending = nullptr, std::uint64_t* unsubmitted = nullptr, std::uint64_t* reserved = nullptr, bool assembled = false) const
    {
        std::lock_guard     lock(mutex);
        const std::uint64_t base  = fetch[1] & 0x1FFFF000U;
        const auto          holds = [&](const Entry& entry)
        {
            return base >= (entry.record.copy.destBase & 0x1FFFF000U) && base < masked(entry.record.destEnd, entry.record.copy.destBase);
        };
        for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry)
        {
            const auto& record = entry->record;
            if (!entry->committed || !holds(*entry))
                continue;
            ResolveSurfaceBinding binding;
            if (const auto failed = ResolveSurfaceForm(fetch, record.copy, record.packing, binding.texture); failed < kResolveSurfaceFormConditions)
            {
                if (formRefusal)
                    *formRefusal = failed;
                if (pair)
                    *pair = ResolveSurfaceFormPair::Of(fetch, record.copy, record.packing, failed);
                return NativeResolvedTextureMiss::Form;
            }
            if (!entry->admitted)
            {
                std::uint64_t newest = 0;
                for (const auto& tile : entry->tiles)
                    if (!tile.admitted)
                        newest = std::max(newest, tile.record.mark);
                if (unsubmitted)
                    *unsubmitted = std::max(*unsubmitted, newest);
                if (!reserved || (!assembled && (entry->width || entry->tiles.size() != 1)))
                    return NativeResolvedTextureMiss::Unmodeled;
                *reserved       = assembled ? newest : record.mark;
                entry->reserved = true;
            }
            const auto& layout = binding.texture.layout;
            if (!covered(*entry, layout.width, layout.height))
                return NativeResolvedTextureMiss::Coverage;
            const bool converted = layout.format == NativeDrawReplayTextureFormat::R32Float;
            if (record.packing != NativeGuestWordPacking::None && !castable && !converted)
                return NativeResolvedTextureMiss::Packing;
            binding.texture.frameTextureId = converted ? ResolveSurfaceDepthTexture(record.mark) : ResolveSurfaceTexture(record.mark);
            binding.mark                   = record.mark;
            binding.version                = entry->version;
            return binding;
        }
        if (pending)
            *pending = std::any_of(entries.begin(), entries.end(), [&](const Entry& entry)
                                   {
                                       return !entry.committed && holds(entry);
                                   });
        return std::nullopt;
    }

    std::optional<NativeRenderFrameTexture> Import(std::uint64_t textureId) const
    {
        std::lock_guard lock(mutex);
        for (const auto* list : { &entries, &retiring })
            for (const auto& entry : *list)
            {
                if (!entry.admitted)
                    continue;
                if (entry.stored.id == textureId)
                    return entry.stored;
                if (entry.record.packing == NativeGuestWordPacking::Depth24Stencil8 && ResolveSurfaceDepthTexture(entry.record.mark) == textureId)
                {
                    auto converted          = entry.stored;
                    converted.id            = textureId;
                    converted.format        = NativeDrawReplayTextureFormat::R32Float;
                    converted.persistentKey = ResolveSurfaceDepthKey(entry.record.mark);
                    converted.importedWords = NativeGuestWordPacking::None;
                    return converted;
                }
            }
        return std::nullopt;
    }

    std::optional<NativeRenderFrameSurface> FrameSurface(std::uint64_t mark, std::uint64_t textureId) const
    {
        std::lock_guard lock(mutex);
        for (const auto* list : { &entries, &retiring })
            for (const auto& entry : *list)
                for (const auto& tile : entry.tiles)
                    if (tile.record.mark == mark)
                    {
                        NativeRenderFrameSurface surface{ textureId, ResolveSurfaceKey(entry.record.mark) };
                        if (entry.record.packing == NativeGuestWordPacking::Depth24Stencil8)
                            surface.depthKey = ResolveSurfaceDepthKey(entry.record.mark);
                        if (entry.width)
                        {
                            surface.x      = tile.record.copy.destX;
                            surface.y      = tile.record.copy.destY;
                            surface.width  = entry.width;
                            surface.height = entry.height;
                        }
                        return surface;
                    }
        return std::nullopt;
    }

    std::vector<std::uint64_t> TakeReleases(const std::function<bool(std::uint64_t)>& referenced)
    {
        std::lock_guard            lock(mutex);
        std::vector<std::uint64_t> keys;
        std::erase_if(retiring, [&](const Entry& entry)
                      {
                          if (entry.reserved && !entry.admitted)
                              return false;
                          // That draw may be recorded, or its content replayed, in the epoch after the one whose swap admitted the entry.
                          if (entry.reserved)
                          {
                              entry.reserved = false;
                              return false;
                          }
                          const auto mark  = entry.record.mark;
                          const bool depth = entry.record.packing == NativeGuestWordPacking::Depth24Stencil8;
                          if (referenced && (referenced(ResolveSurfaceTexture(mark)) || (depth && referenced(ResolveSurfaceDepthTexture(mark)))))
                              return false;
                          keys.push_back(ResolveSurfaceKey(mark));
                          if (depth)
                              keys.push_back(ResolveSurfaceDepthKey(mark));
                          return true;
                      });
        return keys;
    }

    std::vector<ResolveSurfaceRecord> HostCopy(std::uint64_t begin, std::uint64_t end) const
    {
        std::lock_guard                   lock(mutex);
        std::vector<ResolveSurfaceRecord> records;
        for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry)
            if (entry->committed && entry->admitted && entry->state == ResolveSurfaceState::Host && overlaps(*entry, begin, end))
            {
                for (const auto& tile : entry->tiles)
                    records.push_back(tile.record);
                break;
            }
        return records;
    }

    std::optional<std::array<std::uint64_t, 3>> Overlapping(std::uint64_t begin, std::uint64_t end) const
    {
        std::lock_guard lock(mutex);
        for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry)
            if (overlaps(*entry, begin, end))
                return std::array<std::uint64_t, 3>{ entry->record.mark, physical(entry->record.copy.destBase), masked(entry->record.destEnd, entry->record.copy.destBase) };
        return std::nullopt;
    }

    std::optional<EntryView> View(std::uint64_t mark) const
    {
        std::lock_guard lock(mutex);
        for (const auto& entry : entries)
            for (const auto& tile : entry.tiles)
                if (tile.record.mark == mark)
                    return EntryView{ entry.version, entry.state, entry.committed, entry.admitted, entry.width, entry.height };
        return std::nullopt;
    }

    void CountLookup(bool hit) noexcept
    {
        (hit ? hits : misses).fetch_add(1, std::memory_order_relaxed);
    }

    void CountMiss(NativeResolvedTextureMiss miss) noexcept
    {
        if (miss == NativeResolvedTextureMiss::Form)
            missForm.fetch_add(1, std::memory_order_relaxed);
        else if (miss == NativeResolvedTextureMiss::Coverage)
            missCoverage.fetch_add(1, std::memory_order_relaxed);
        else if (miss == NativeResolvedTextureMiss::Unmodeled)
            missUnmodeled.fetch_add(1, std::memory_order_relaxed);
    }

    void CountPending() noexcept
    {
        missPending.fetch_add(1, std::memory_order_relaxed);
    }

    void CountSubmit() noexcept
    {
        submits.fetch_add(1, std::memory_order_relaxed);
    }

    void CountDepthView() noexcept
    {
        depthViews.fetch_add(1, std::memory_order_relaxed);
    }

    // Converted depth textures keep the base level only, so bytes-path consumers may sample levels the converter lacks.
    bool NoteDepthConsumer(std::uint64_t pixelShader, std::uint32_t caller)
    {
        std::lock_guard lock(mutex);
        if (depthConsumers.size() >= kDepthConsumers || !depthConsumers.emplace(pixelShader, caller).second)
            return false;
        newDepthConsumers.emplace_back(pixelShader, caller);
        return true;
    }

    // The consumer set only grows, so consecutive identical requests on this thread can skip the lookup.
    bool NoteDepthConsumerAgain(std::uint64_t pixelShader, std::uint32_t caller)
    {
        struct Asked
        {
            std::uint64_t registry = 0, pixelShader = 0;
            std::uint32_t caller = 0;
        };

        static thread_local Asked asked;
        if (asked.registry == serial && asked.pixelShader == pixelShader && asked.caller == caller)
            return false;
        NoteDepthConsumer(pixelShader, caller);
        asked = { serial, pixelShader, caller };
        return true;
    }

    std::vector<std::pair<std::uint64_t, std::uint32_t>> TakeNewDepthConsumers()
    {
        std::lock_guard lock(mutex);
        return std::exchange(newDepthConsumers, {});
    }

    bool NoteFormPair(const ResolveSurfaceFormPair& pair)
    {
        std::lock_guard lock(mutex);
        if (const auto found = formPairs.find(pair); found != formPairs.end())
        {
            ++found->second;
            return false;
        }
        if (formPairs.size() >= kFormPairs)
            return false;
        formPairs.emplace(pair, 1);
        newFormPairs.push_back(pair);
        return true;
    }

    std::vector<ResolveSurfaceFormPair> TakeNewFormPairs()
    {
        std::lock_guard lock(mutex);
        return std::exchange(newFormPairs, {});
    }

    std::vector<std::pair<ResolveSurfaceFormPair, std::uint64_t>> FormPairs() const
    {
        std::lock_guard lock(mutex);
        return { formPairs.begin(), formPairs.end() };
    }

    ResolveSurfaceCounts TakeCounts()
    {
        ResolveSurfaceCounts counts;
        counts.hits           = hits.exchange(0, std::memory_order_relaxed);
        counts.misses         = misses.exchange(0, std::memory_order_relaxed);
        counts.overlaps       = overlapCount.exchange(0, std::memory_order_relaxed);
        counts.droppedCovered = droppedCovered.exchange(0, std::memory_order_relaxed);
        counts.owedDropped    = owedDropped.exchange(0, std::memory_order_relaxed);
        counts.unlockedWrites = unlockedWrites.exchange(0, std::memory_order_relaxed);
        counts.refused        = refusedCount.exchange(0, std::memory_order_relaxed);
        counts.missForm       = missForm.exchange(0, std::memory_order_relaxed);
        counts.missCoverage   = missCoverage.exchange(0, std::memory_order_relaxed);
        counts.missUnmodeled  = missUnmodeled.exchange(0, std::memory_order_relaxed);
        counts.missPending    = missPending.exchange(0, std::memory_order_relaxed);
        counts.depthViews     = depthViews.exchange(0, std::memory_order_relaxed);
        counts.submits        = submits.exchange(0, std::memory_order_relaxed);
        counts.lockReadbacks  = lockReadbacks.exchange(0, std::memory_order_relaxed);
        counts.flushes        = flushes.exchange(0, std::memory_order_relaxed);
        counts.heldBytes      = heldBytes.load(std::memory_order_relaxed);
        std::lock_guard lock(mutex);
        counts.entries = entries.size();
        for (const auto& entry : owed)
            counts.owed += entry.tiles.size();
        return counts;
    }

    std::size_t Size() const
    {
        std::lock_guard lock(mutex);
        return entries.size();
    }

    void SetBarrier(std::function<void()> barrier)
    {
        std::lock_guard lock(barrierMutex);
        this->barrier = std::move(barrier);
    }

    void Barrier() const
    {
        std::function<void()> run;
        {
            std::lock_guard lock(barrierMutex);
            run = barrier;
        }
        if (run)
            run();
    }

    bool Touches(const ResolveSurfaceLockRanges& ranges) const
    {
        std::lock_guard lock(mutex);
        for (const auto* list : { &entries, &owed })
            for (const auto& entry : *list)
                for (const auto& [begin, end] : ranges)
                    if (begin < end && overlaps(entry, begin, end))
                        return true;
        return false;
    }

    bool UnlockTouches(std::uint32_t object) const
    {
        ResolveSurfaceLockRanges ranges{};
        {
            std::lock_guard lock(mutex);
            const auto      found = locks.find(object);
            if (found == locks.end() || found->second.depth != 1)
                return false;
            ranges = found->second.ranges;
        }
        return Touches(ranges);
    }

    bool TilesPending() const
    {
        std::lock_guard lock(mutex);
        return std::any_of(entries.begin(), entries.end(), [](const Entry& entry)
                           {
                               return !entry.committed;
                           });
    }

private:
    struct Tile
    {
        ResolveSurfaceRecord record;
        bool                 admitted = false, landed = false;
        bool                 skipped = false;
    };

    struct Entry
    {
        ResolveSurfaceRecord     record;
        std::vector<Tile>        tiles;
        std::uint32_t            width = 0, height = 0;
        std::uint64_t            version   = 1;
        ResolveSurfaceState      state     = ResolveSurfaceState::Host;
        bool                     committed = false, admitted = false, endAtUnlock = false;
        mutable bool             reserved = false;
        bool                     complete = false;
        NativeRenderFrameTexture stored;
    };

    // Under the registry lock, call Begin before changing anything Find reads. Keep the affected
    // scene_input_epoch.h buckets marked until the change completes.
    struct Moved
    {
        Moved() noexcept = default;

        Moved(const Moved&)            = delete;
        Moved& operator=(const Moved&) = delete;

        void Begin(const Entry& entry) noexcept
        {
            bracket.Begin(physical(entry.record.copy.destBase) & ~std::uint64_t(0xFFF), masked(entry.record.destEnd, entry.record.copy.destBase));
        }

        SceneInputBracket bracket;
    };

    struct Lock
    {
        std::array<std::pair<std::uint64_t, std::uint64_t>, 2> ranges{};
        std::uint32_t                                          depth = 0;
        std::uint64_t                                          order = 0;
        bool                                                   write = false;
    };

    static std::uint64_t nextSerial() noexcept
    {
        static std::atomic<std::uint64_t> last{ 0 };
        return ++last;
    }

    const std::uint64_t serial;
    mutable std::mutex  mutex;
    std::vector<Entry>  entries, retiring;
    std::vector<Entry>  owed;
    // Ended keys wait for frame release. Covering resolves, frees and landing stores drop images;
    // unmodeled writes owe now. Other unlanded tiles stay host-owned until needed or kOwed overflows.
    std::unordered_map<std::uint32_t, Lock>              locks;
    std::uint64_t                                        lockOrder = 0;
    std::atomic<std::uint64_t>                           hits{ 0 }, misses{ 0 }, overlapCount{ 0 }, unlockedWrites{ 0 }, refusedCount{ 0 };
    std::atomic<std::uint64_t>                           missForm{ 0 }, missCoverage{ 0 }, missUnmodeled{ 0 }, missPending{ 0 };
    std::map<ResolveSurfaceFormPair, std::uint64_t>      formPairs;
    std::vector<ResolveSurfaceFormPair>                  newFormPairs;
    std::atomic<std::uint64_t>                           depthViews{ 0 }, submits{ 0 }, droppedCovered{ 0 }, owedDropped{ 0 };
    std::map<std::uint64_t, std::uint32_t>               depthConsumers;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> newDepthConsumers;
    std::atomic<std::uint64_t>                           lockReadbacks{ 0 }, flushes{ 0 }, heldBytes{ 0 };
    Endings                                              endings;
    bool                                                 trackEndings = false;
    std::mutex                                           settleMutex;
    // Registry mutex is a leaf; Settle invokes the owner outside it. Owed images serve no fetch but
    // remain until a lock, read or newer image needs them, a covering or landing store frees them, or kOwed forces settlement.
    std::function<void(const ResolveSurfaceLockRanges*)> settle;
    mutable std::mutex                                   barrierMutex;
    std::function<void()>                                barrier;

    static std::uint64_t physical(std::uint64_t address) noexcept
    {
        return address & 0x1FFFFFFFU;
    }

    static std::uint64_t masked(std::uint64_t end, std::uint32_t base) noexcept
    {
        return physical(base) + (end - base);
    }

    static bool overlaps(const Entry& entry, std::uint64_t begin, std::uint64_t end) noexcept
    {
        const auto first = physical(entry.record.copy.destBase), last = masked(entry.record.destEnd, entry.record.copy.destBase);
        const auto from = physical(begin);
        return from < last && first < from + (end - begin);
    }

    static bool sameRange(const ResolveSurfaceRecord& left, const ResolveSurfaceRecord& right) noexcept
    {
        return physical(left.copy.destBase) == physical(right.copy.destBase) && left.destEnd - left.copy.destBase == right.destEnd - right.copy.destBase;
    }

    static bool sameDestination(const ResolveSurfaceRecord& left, const ResolveSurfaceRecord& right) noexcept
    {
        return sameRange(left, right) && left.copy.destPitch == right.copy.destPitch && left.copy.destInfo == right.copy.destInfo &&
               left.copy.destFetch == right.copy.destFetch && left.packing == right.packing;
    }

    static bool fits(const Entry& entry, const Tile& tile) noexcept
    {
        const auto& copy = tile.record.copy;
        return copy.rectWidth && copy.rectHeight && std::uint64_t(copy.destX) + copy.rectWidth <= entry.width && std::uint64_t(copy.destY) + copy.rectHeight <= entry.height;
    }

    static bool writes(const Entry& entry, std::uint64_t x0, std::uint64_t y0, std::uint64_t x1, std::uint64_t y1)
    {
        std::vector<std::uint64_t> xs{ x0, x1 }, ys{ y0, y1 };
        for (const auto& tile : entry.tiles)
        {
            const auto& copy = tile.record.copy;
            xs.push_back(std::clamp<std::uint64_t>(copy.destX, x0, x1));
            xs.push_back(std::clamp<std::uint64_t>(std::uint64_t(copy.destX) + copy.rectWidth, x0, x1));
            ys.push_back(std::clamp<std::uint64_t>(copy.destY, y0, y1));
            ys.push_back(std::clamp<std::uint64_t>(std::uint64_t(copy.destY) + copy.rectHeight, y0, y1));
        }
        for (auto* edges : { &xs, &ys })
        {
            std::sort(edges->begin(), edges->end());
            edges->erase(std::unique(edges->begin(), edges->end()), edges->end());
        }
        for (std::size_t i = 0; i + 1 < xs.size(); ++i)
            for (std::size_t j = 0; j + 1 < ys.size(); ++j)
                if (std::none_of(entry.tiles.begin(), entry.tiles.end(), [&](const Tile& tile)
                                 {
                                     const auto& copy = tile.record.copy;
                                     return copy.destX <= xs[i] && std::uint64_t(copy.destX) + copy.rectWidth >= xs[i + 1] && copy.destY <= ys[j] &&
                                            std::uint64_t(copy.destY) + copy.rectHeight >= ys[j + 1];
                                 }))
                    return false;
        return true;
    }

    static bool covered(const Entry& entry, std::uint32_t width, std::uint32_t height) noexcept
    {
        if (entry.width)
            return entry.width == width && entry.height == height && entry.complete;
        const auto& copy = entry.record.copy;
        return !copy.destX && !copy.destY && copy.rectWidth == width && copy.rectHeight == height;
    }

    static bool covers(const Entry& newer, const Entry& older)
    {
        return std::all_of(older.tiles.begin(), older.tiles.end(), [&](const Tile& tile)
                           {
                               const auto& copy = tile.record.copy;
                               return writes(newer, copy.destX, copy.destY, std::uint64_t(copy.destX) + copy.rectWidth, std::uint64_t(copy.destY) + copy.rectHeight);
                           });
    }

    // Proven full-overwrite byte extent only: whole 32-row tile rows across the full pitch from the origin, 32-bit stores. 0 proves none.
    static std::uint64_t wholeBytes(const ResolveSurfaceRecord& record) noexcept
    {
        const auto& copy  = record.copy;
        const auto  pitch = copy.destPitch & 0x3FFF;
        if ((copy.destInfo & 0x78) || copy.destX || copy.destY || !pitch || pitch % 32 || copy.rectWidth != pitch || !copy.rectHeight || copy.rectHeight % 32)
            return 0;
        return std::min<std::uint64_t>(std::uint64_t(pitch) * copy.rectHeight * 4, record.destEnd - copy.destBase);
    }

    static bool wholeOver(const Entry& newer, const Entry& older)
    {
        const auto first = physical(older.record.copy.destBase), last = masked(older.record.destEnd, older.record.copy.destBase);
        return std::any_of(newer.tiles.begin(), newer.tiles.end(), [&](const Tile& tile)
                           {
                               const auto& record = tile.record;
                               const auto  base   = physical(record.copy.destBase);
                               return base <= first && last <= base + wholeBytes(record) &&
                                      std::all_of(older.tiles.begin(), older.tiles.end(), [&](const Tile& old)
                                                  {
                                                      return old.record.mark < record.mark;
                                                  });
                           });
    }

    bool lockedAny(const Entry& entry) const
    {
        for (const auto& [object, open] : locks)
            for (const auto& [begin, end] : open.ranges)
                if (begin < end && overlaps(entry, begin, end))
                    return true;
        return false;
    }

    enum class Ending : std::uint8_t
    {
        Dropped, // guest memory no longer needs them
        Owed,    // its unlanded tiles stay owed
        OwedNow, // they land now
    };

    void noteEnded(const Entry& entry, Ending ending)
    {
        if (!trackEndings)
            return;
        if (ending != Ending::Owed)
        {
            auto& marks = ending == Ending::Dropped ? endings.dropped : endings.owed;
            for (const auto& tile : entry.tiles)
                marks.push_back(tile.record.mark);
            return;
        }
        Entry kept;
        kept.record = entry.record;
        kept.width  = entry.width;
        kept.height = entry.height;
        for (const auto& tile : entry.tiles)
            if (!tile.landed && !tile.skipped)
                kept.tiles.push_back(tile);
        if (kept.tiles.empty())
            return;
        owed.push_back(std::move(kept));
        if (owed.size() > kOwed)
        {
            for (const auto& tile : owed.front().tiles)
                endings.owed.push_back(tile.record.mark);
            owed.erase(owed.begin());
        }
    }

    template <typename Predicate>
    void endOwed(Predicate&& predicate, Ending ending)
    {
        std::erase_if(owed, [&](const Entry& entry)
                      {
                          if (!predicate(entry))
                              return false;
                          if (ending == Ending::Dropped)
                              owedDropped.fetch_add(entry.tiles.size(), std::memory_order_relaxed);
                          auto& marks = ending == Ending::Dropped ? endings.dropped : endings.owed;
                          for (const auto& tile : entry.tiles)
                              marks.push_back(tile.record.mark);
                          return true;
                      });
    }

    void forgetOwed(std::uint64_t mark)
    {
        for (auto& entry : owed)
            std::erase_if(entry.tiles, [&](const Tile& tile)
                          {
                              return tile.record.mark == mark;
                          });
        std::erase_if(owed, [](const Entry& entry)
                      {
                          return entry.tiles.empty();
                      });
    }

    bool writeLocked(const Entry& entry) const
    {
        for (const auto& [object, open] : locks)
            if (open.write)
                for (const auto& [begin, end] : open.ranges)
                    if (begin < end && overlaps(entry, begin, end))
                        return true;
        return false;
    }

    Entry* live(std::uint64_t mark)
    {
        for (auto& entry : entries)
            for (const auto& tile : entry.tiles)
                if (tile.record.mark == mark)
                    return &entry;
        return nullptr;
    }

    static Tile* tileOf(Entry& entry, std::uint64_t mark) noexcept
    {
        for (auto& tile : entry.tiles)
            if (tile.record.mark == mark)
                return &tile;
        return nullptr;
    }

    template <typename Predicate>
    void endWhere(Moved& moved, Predicate&& predicate, std::pair<std::uint64_t, std::uint64_t> handled = {}, Ending ending = Ending::Owed)
    {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> pending;
        std::erase_if(entries, [&](Entry& entry)
                      {
                          if (!predicate(std::as_const(entry)))
                              return false;
                          moved.Begin(entry);
                          if (!entry.committed)
                              pending.emplace_back(entry.record.copy.destBase, std::uint64_t(entry.record.copy.destBase) + (entry.record.destEnd - entry.record.copy.destBase));
                          noteEnded(entry, ending);
                          retiring.push_back(std::move(entry));
                          return true;
                      });
        if (pending.empty())
            return;
        std::erase_if(entries, [&](Entry& entry)
                      {
                          if (!entry.committed || (handled.first < handled.second && overlaps(entry, handled.first, handled.second)) ||
                              std::none_of(pending.begin(), pending.end(), [&](const auto& range)
                                           {
                                               return overlaps(entry, range.first, range.second);
                                           }))
                              return false;
                          moved.Begin(entry);
                          overlapCount.fetch_add(1, std::memory_order_relaxed);
                          noteEnded(entry, ending);
                          retiring.push_back(std::move(entry));
                          return true;
                      });
    }

    void commit(Moved& moved, std::uint64_t mark)
    {
        const auto found = std::find_if(entries.begin(), entries.end(), [&](const Entry& entry)
                                        {
                                            return entry.record.mark == mark;
                                        });
        if (found == entries.end())
            return;
        moved.Begin(*found);
        found->committed                 = true;
        const auto                 index = static_cast<std::size_t>(found - entries.begin());
        const auto&                newer = entries[index];
        const auto                 begin = std::uint64_t(newer.record.copy.destBase), end = begin + (newer.record.destEnd - newer.record.copy.destBase);
        std::uint64_t              version = 1;
        std::vector<std::uint64_t> dropped, ended;
        for (const auto& entry : entries)
            if (entry.record.mark != mark && entry.committed && overlaps(entry, begin, end))
            {
                if (sameRange(entry.record, newer.record) && covers(newer, entry))
                {
                    version = std::max(version, entry.version + 1);
                    dropped.push_back(entry.record.mark);
                }
                else if (wholeOver(newer, entry))
                {
                    droppedCovered.fetch_add(1, std::memory_order_relaxed);
                    dropped.push_back(entry.record.mark);
                }
                else
                {
                    overlapCount.fetch_add(1, std::memory_order_relaxed);
                    ended.push_back(entry.record.mark);
                }
            }
        endOwed(
            [&](const Entry& entry)
            {
                return overlaps(entry, begin, end) && ((sameRange(entry.record, newer.record) && covers(newer, entry)) || wholeOver(newer, entry));
            },
            Ending::Dropped);
        for (const auto* marks : { &dropped, &ended })
            endWhere(
                moved,
                [&](const Entry& entry)
                {
                    return std::find(marks->begin(), marks->end(), entry.record.mark) != marks->end();
                },
                {},
                marks == &ended ? Ending::Owed : Ending::Dropped);
        live(mark)->version = version;
    }
};

namespace detail
{

inline std::mutex& ResolveSurfacesMutex()
{
    static std::mutex mutex;
    return mutex;
}

inline std::weak_ptr<ResolveSurfaceRegistry>& PublishedResolveSurfaceSlot()
{
    static std::weak_ptr<ResolveSurfaceRegistry> slot;
    return slot;
}

} // namespace detail

inline void PublishResolveSurfaces(const std::shared_ptr<ResolveSurfaceRegistry>& surfaces)
{
    std::lock_guard lock(detail::ResolveSurfacesMutex());
    detail::PublishedResolveSurfaceSlot() = surfaces;
    SetGuestResourceObserver(kGuestResolveSurfaces, surfaces != nullptr);
}

inline std::shared_ptr<ResolveSurfaceRegistry> PublishedResolveSurfaces()
{
    std::lock_guard lock(detail::ResolveSurfacesMutex());
    auto            surfaces = detail::PublishedResolveSurfaceSlot().lock();
    if (!surfaces)
        SetGuestResourceObserver(kGuestResolveSurfaces, false);
    return surfaces;
}

} // namespace rerevved::gpu::guest_d3d
