#include "building_veteran_rules.h"

#include <rex/ppc.h>

void ApplyBuildingVeteranRank(PPCRegister& rank, PPCRegister& type, PPCRegister& buildings)
{
    const auto masks = rerevved::building_veteran::EffectiveMasks();
    if ((masks.ship | masks.plane) == 0)
    {
        return;
    }
    rank.s64 = rerevved::building_veteran::VeteranRank(masks, type.s32, buildings.u32, rank.s32);
}
