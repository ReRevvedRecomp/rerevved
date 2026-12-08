#include "resource_identity_overrides.h"
#include "start_resources_runtime.h"

#include <algorithm>
#include <bit>
#include <cstdint>

#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

void ApplyResourceIdentityOverride(PPCRegister& tileIndex, PPCRegister& coordinateSum, PPCRegister& terrainBase)
{
    namespace overrides = rerevved::resource_identity_overrides;
    const auto snapshot = overrides::Current();
    // Callers such as city work-tile totals pass coordinates with stale high
    // words; the native reader indexes with the low word, so match on it too.
    if (snapshot->empty())
    {
        return;
    }
    const auto found = std::lower_bound(snapshot->begin(), snapshot->end(), tileIndex.u32, [](overrides::Record record, uint32_t index)
                                        {
                                            return record.tileIndex < index;
                                        });
    if (found == snapshot->end() || found->tileIndex != tileIndex.u32)
    {
        return;
    }
    const uint64_t address = uint64_t{ terrainBase.u32 } + tileIndex.u32;
    if (address < 0x10000 || address >= 0xFFFFF000ull)
    {
        return;
    }
    auto* memory = REX_KERNEL_MEMORY();
    auto* heap   = memory ? memory->LookupHeap(static_cast<uint32_t>(address)) : nullptr;
    if (!heap || heap->QueryRangeAccess(static_cast<uint32_t>(address), static_cast<uint32_t>(address)) == rex::memory::PageAccess::kNoAccess)
    {
        return;
    }
    const auto terrain = std::bit_cast<int8_t>(*memory->TranslateVirtual<const uint8_t*>(static_cast<uint32_t>(address)));
    // Only full r8 changes. Presence, forbidden flags and player gates stay native.
    coordinateSum.u64 = overrides::CoordinateSum(*snapshot, tileIndex.u32, terrain, coordinateSum.u64);
}

bool SkipBalancedIndiaStartingResource()
{
    return rerevved::start_resources::SuppressIndiaStartingResource();
}
