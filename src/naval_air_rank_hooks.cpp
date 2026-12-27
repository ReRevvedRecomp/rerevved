#include "naval_air_rank_rules.h"

#include <cstring>

#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace
{

class GuestWorld final
{
public:
    bool Read(uint32_t address, void* out, uint32_t size)
    {
        if (!size || address < 0x10000 || uint64_t{ address } + size > 0xFFFFF000ull)
        {
            return false;
        }
        auto* memory = REX_KERNEL_MEMORY();
        if (!memory)
        {
            return false;
        }
        auto* heap = memory->LookupHeap(address);
        if (!heap || memory->LookupHeap(address + size - 1) != heap ||
            heap->QueryRangeAccess(address, address + size - 1) == rex::memory::PageAccess::kNoAccess)
        {
            return false;
        }
        std::memcpy(out, memory->TranslateVirtual<const uint8_t*>(address), size);
        return true;
    }
};

} // namespace

void ApplyNavalAirRankAttackerGate(PPCRegister& flags, PPCRegister& type)
{
    flags.u64 = rerevved::naval_air_rank::RankGateFlags(rerevved::naval_air_rank::EnabledClasses(), type.s32, flags.u32);
}

void ApplyNavalAirRankDefenderGate(PPCRegister& flags, PPCRegister& type)
{
    flags.u64 = rerevved::naval_air_rank::RankGateFlags(rerevved::naval_air_rank::EnabledClasses(), type.s32, flags.u32);
}

void ApplyNavalAirRankPromotionClip(PPCRegister& clip, PPCRegister& unitOffset, PPCRegister& unitTable)
{
    const uint32_t classes = rerevved::naval_air_rank::EnabledClasses();
    if (!classes)
    {
        return;
    }
    GuestWorld     world;
    const uint64_t record = uint64_t{ unitTable.u32 } + unitOffset.u32;
    uint8_t        type   = 0;
    uint8_t        action[2]{};
    if (record > UINT32_MAX - 42 || !world.Read(static_cast<uint32_t>(record) + 1, &type, 1) || !world.Read(static_cast<uint32_t>(record) + 40, action, sizeof(action)))
    {
        return;
    }
    clip.s64 = rerevved::naval_air_rank::PromotionClip(classes, static_cast<int16_t>((action[0] << 8) | action[1]), static_cast<int8_t>(type), clip.s32);
}
