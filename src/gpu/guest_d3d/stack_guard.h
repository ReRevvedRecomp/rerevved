#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rerevved::gpu::guest_d3d
{

// A consume is exact only when Original's stack saves, [limit, r1 + above) including prologue saves and
// nested frames, cannot overwrite a modeled byte; limit is KPCR+0x74 stack_end_ptr read through r13. Unknown
// bounds refuse (zero r13, unreadable KPCR, empty range, r1 outside it, too small `frame`, KPCR in the reach).

inline constexpr std::uint32_t kPcrStackBaseOffset  = 0x70;
inline constexpr std::uint32_t kPcrStackLimitOffset = 0x74;
inline constexpr std::uint32_t kPcrStackBytes       = 0x80;

struct StackFrame
{
    std::uint32_t pcr = 0;
    std::uint32_t sp  = 0;
};

// above = caller parameters at or above entry r1; frame = own prologue stwu/saves below r1. Fewer
// frame bytes to the stack limit refuses.
struct StackFootprint
{
    std::uint32_t above      = 0;
    std::uint32_t deviceSpan = 0;
    std::uint32_t frame      = 0;
};

struct StackObject
{
    std::uint32_t address = 0;
    std::uint32_t bytes   = 0;
};

class StackReach
{
public:
    constexpr StackReach() noexcept = default;

    // Unknown when the range is empty or inverted, `sp` is outside [limit, base], or fewer than `frame`
    // bytes lie between the limit and `sp` (the entry function's own prologue would store below the limit).
    static constexpr StackReach Between(std::uint32_t limit, std::uint32_t base, std::uint32_t sp, std::uint32_t above, std::uint32_t frame = 0) noexcept
    {
        StackReach reach;
        if (limit == 0 || limit >= base || sp < limit || sp > base || sp - limit < frame)
            return reach;
        reach.low_   = limit;
        reach.high_  = std::uint64_t{ sp } + above;
        reach.known_ = true;
        return reach;
    }

    template <class Read>
    static StackReach Of(const Read& read, std::uint32_t pcr, std::uint32_t sp, std::uint32_t above, std::uint32_t frame = 0)
    {
        if (pcr == 0 || pcr > 0xFFFFFFFFU - kPcrStackBytes)
            return {};
        std::uint32_t base = 0, limit = 0;
        if (!read(pcr + kPcrStackBaseOffset, base) || !read(pcr + kPcrStackLimitOffset, limit))
            return {};
        const auto reach = Between(limit, base, sp, above, frame);
        if (!reach.Known() || reach.Overlaps(pcr, kPcrStackBytes))
            return {};
        return reach;
    }

    constexpr bool Known() const noexcept
    {
        return known_;
    }

    // True when [address, address + bytes) shares a byte with the reach, the object cannot be placed (runs
    // past 2^32), or the reach is unknown. An empty object or empty reach overlaps nothing.
    constexpr bool Overlaps(std::uint64_t address, std::uint64_t bytes) const noexcept
    {
        if (bytes == 0)
            return false;
        if (!known_ || address + bytes > (std::uint64_t{ 1 } << 32))
            return true;
        return low_ < high_ && address < high_ && low_ < address + bytes;
    }

    constexpr bool Overlaps(const StackObject& object) const noexcept
    {
        return Overlaps(object.address, object.bytes);
    }

    template <std::size_t N>
    constexpr bool OverlapsAny(const std::array<StackObject, N>& objects) const noexcept
    {
        for (const auto& object : objects)
            if (Overlaps(object))
                return true;
        return false;
    }

    constexpr std::uint64_t Low() const noexcept
    {
        return low_;
    }

    constexpr std::uint64_t High() const noexcept
    {
        return high_;
    }

private:
    std::uint64_t low_   = 0;
    std::uint64_t high_  = 0;
    bool          known_ = false;
};

// Tested before any guest word of the model is read. True means refuse.
template <class Read>
bool StackReachRefuses(const Read& read, const StackFrame& frame, const StackFootprint& footprint, std::uint32_t g, StackReach& reach)
{
    reach = StackReach::Of(read, frame.pcr, frame.sp, footprint.above, footprint.frame);
    return !reach.Known() || reach.Overlaps(g, footprint.deviceSpan);
}

// Guest reads never wrap at 2^32; known reach fails past the limit, unknown
// reach leaves it possible.
inline bool StackReachesObject(const StackReach& reach, std::uint32_t object, std::uint64_t offset, std::uint64_t bytes)
{
    if (object == 0)
        return false;
    const std::uint64_t start = std::uint64_t{ object } + offset;
    if (reach.Known() && start + bytes > (std::uint64_t{ 1 } << 32))
        return false;
    return reach.Overlaps(start, bytes);
}

template <class Read>
bool StackReachesPointee(const Read& read, const StackReach& reach, std::uint64_t pointer, std::uint64_t offset, std::uint64_t bytes)
{
    std::uint32_t value = 0;
    if (pointer > 0xFFFFFFFFULL - 3 || !read(static_cast<std::uint32_t>(pointer), value))
        return false;
    return StackReachesObject(reach, value, offset, bytes);
}

// Allocator metadata: G+0x34CC pool object reads base/size at+152/+156(160-byte
// reach); G+0x2A90 progress reads+4. Models never read/write the fixed buffer
// itself.
inline constexpr std::uint32_t kStackPoolObjectWord  = 0x34CC;
inline constexpr std::uint32_t kStackPoolObjectBytes = 160;
inline constexpr std::uint32_t kStackProgressWord    = 0x2A90;
inline constexpr std::uint32_t kStackProgressOffset  = 4;

template <class Read>
bool StackReachesAllocator(const Read& read, const StackReach& reach, std::uint32_t g)
{
    return StackReachesPointee(read, reach, std::uint64_t{ g } + kStackPoolObjectWord, 0, kStackPoolObjectBytes) ||
           StackReachesPointee(read, reach, std::uint64_t{ g } + kStackProgressWord, kStackProgressOffset, 4);
}

} // namespace rerevved::gpu::guest_d3d
