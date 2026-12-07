#include "raging_barbarians_hooks.h"
#include "raging_barbarians_settings.h"

#include <cstdint>

void FreezeRagingBarbariansForGame()
{
    rerevved::raging_barbarians::FreezeForGame();
}

void ApplyRagingBarbariansFecundity(PPCRegister& fecundity, [[maybe_unused]] PPCRegister& cityBase, [[maybe_unused]] PPCRegister& cityOffset)
{
    // CityUpdate 0x82D153E4 follows extsh r10,r11 and both native owner guards.
    // Only r10 changes; q+1, weighted presence, mode suppression and credit stay native.
    const auto evaluation = rerevved::raging_barbarians::Evaluate(fecundity.s32);
    if (evaluation.enabled)
    {
        fecundity.s64 = evaluation.finalValue;
    }
}

void ApplyRagingBarbariansAggression(PPCRegister& aggression, [[maybe_unused]] PPCRegister& cityOrdinal)
{
    // 0x82CB3F44 follows the native city-owner guard and precedes both extsh reads.
    // Override r11 so the zero/99 arm and native 3-a threshold use the same input.
    const auto evaluation = rerevved::raging_barbarians::Evaluate(aggression.s16);
    if (evaluation.enabled)
    {
        aggression.s64 = evaluation.finalValue;
    }
}
