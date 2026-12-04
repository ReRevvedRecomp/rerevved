#include "naval_air_rank_rules.h"

#include <cstring>

#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace
{

class GuestWorld final : public rerevved::naval_air_rank::World
{
public:
    bool Read(uint32_t address, void* out, uint32_t size) override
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

bool skipVeteranAction(PPCRegister& unitOffset)
{
    if (!rerevved::naval_air_rank::IsEnabled())
    {
        return false;
    }
    GuestWorld world;
    return rerevved::naval_air_rank::SkipsVeteranAction(world, unitOffset.u32);
}

} // namespace

void ApplyNavalAirRankAttackerGate(PPCRegister& flags, PPCRegister& type)
{
    flags.u64 = rerevved::naval_air_rank::RankGateFlags(rerevved::naval_air_rank::IsEnabled(), type.s32, flags.u32);
}

void ApplyNavalAirRankDefenderGate(PPCRegister& flags, PPCRegister& type)
{
    flags.u64 = rerevved::naval_air_rank::RankGateFlags(rerevved::naval_air_rank::IsEnabled(), type.s32, flags.u32);
}

// Attacker Veteran arm, before the displaced sthx that stores action 2.
// r31 is the attacker unit record offset. True resumes after the store.
bool SkipNavalAirRankAttackerVeteranAction(PPCRegister& unitOffset)
{
    return skipVeteranAction(unitOffset);
}

// Defender Veteran arm, before the displaced sthx that stores action 2.
// r22 is the defender unit record offset. True resumes after the store.
bool SkipNavalAirRankDefenderVeteranAction(PPCRegister& unitOffset)
{
    return skipVeteranAction(unitOffset);
}
