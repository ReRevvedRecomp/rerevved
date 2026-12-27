#include "owned_state_hooks.h"

#include "guest_memory.h"

#include <cstring>

namespace rerevved::gpu::guest_d3d
{

bool ReadOwnedShadowRanges(std::uint32_t graphics, const OwnedRange* ranges, std::size_t count, std::uint8_t* shadow) noexcept
{
    if (!graphics || (graphics & 3) || graphics > UINT32_MAX - kShadowBytes)
        return false;
    try
    {
        // The pinned view would count device pin hits, which observer reads must not change.
        auto view = ViewGuestMemory(graphics, kShadowBytes, false);
        if (view.size() != kShadowBytes)
            return false;
        for (std::size_t i = 0; i < count; ++i)
            if (!CopyGuestGuarded(shadow + ranges[i].begin, view.data() + ranges[i].begin, ranges[i].size))
                return false;
        return true;
    }
    catch (...)
    {
        return false;
    }
}

} // namespace rerevved::gpu::guest_d3d
