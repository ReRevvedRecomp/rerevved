#include "unique_era_abilities_registry.h"
#include "unique_unit_rules_registry.h"

#include <cstdint>
#include <limits>

#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "unit_catalog_api.h"

namespace
{

constexpr uint32_t kPlayerCivilizations = 0x830ECD28;
constexpr int32_t  kPlayerCount         = 8;

bool tryReadCivilization(int32_t player, CivilizationId& civilization)
{
    if (player < 0 || player >= kPlayerCount)
    {
        return false;
    }

    auto* memory = REX_KERNEL_MEMORY();
    if (!memory)
    {
        return false;
    }
    const uint32_t address =
        kPlayerCivilizations + static_cast<uint32_t>(player) * sizeof(uint32_t);
    auto* heap = memory->LookupHeap(address);
    if (!heap || heap->QueryRangeAccess(address, address + 3) ==
                     rex::memory::PageAccess::kNoAccess)
    {
        return false;
    }

    const auto*    source = memory->TranslateVirtual<const uint8_t*>(address);
    const uint32_t value  = (uint32_t{ source[0] } << 24) |
                            (uint32_t{ source[1] } << 16) |
                            (uint32_t{ source[2] } << 8) | uint32_t{ source[3] };
    if (value >= CIVILIZATION_COUNT)
    {
        return false;
    }
    civilization = static_cast<CivilizationId>(value);
    return true;
}

void applyBaseValue(PPCRegister&             player,
                    PPCRegister&             unitType,
                    PPCRegister&             value,
                    UniqueUnitScalarProperty property)
{
    CivilizationId civilization = CIVILIZATION_UNKNOWN;
    if (!tryReadCivilization(player.s32, civilization))
    {
        return;
    }

    UnitIdentityId identity = UNIT_IDENTITY_BASE;
    if (!rerevved::unit_catalog::TryResolveUnitIdentity(
            civilization, unitType.s32, identity) ||
        identity == UNIT_IDENTITY_BASE)
    {
        return;
    }

    UniqueUnitScalarEvaluation evaluation{};
    if (rerevved::unique_unit_rules::TryEvaluate(civilization,
                                                 unitType.s32,
                                                 identity,
                                                 property,
                                                 value.s32,
                                                 evaluation))
    {
        value.s64 = evaluation.finalValue;
    }
}

} // namespace

void ApplyUniqueUnitBaseAttack(PPCRegister& player,
                               PPCRegister& unitType,
                               PPCRegister& value)
{
    applyBaseValue(player,
                   unitType,
                   value,
                   UNIQUE_UNIT_SCALAR_BASE_ATTACK);

    // The Archers ability adds one after any identity rule, once per read. Zero
    // stays zero: the native reader treats it as non-combat.
    if ((unitType.s32 == UNIT_TYPE_ARCHER ||
         unitType.s32 == UNIT_TYPE_CROSSBOW_ARCHER) &&
        value.s32 > 0 && value.s32 < std::numeric_limits<int32_t>::max() &&
        rerevved::unique_era_abilities::IsAbilityActiveForPlayer(
            player.s32, ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK))
    {
        value.s64 = int64_t{ value.s32 } + 1;
    }
}

void ApplyUniqueUnitBaseDefense(PPCRegister& player,
                                PPCRegister& unitType,
                                PPCRegister& value)
{
    applyBaseValue(player,
                   unitType,
                   value,
                   UNIQUE_UNIT_SCALAR_BASE_DEFENSE);
}
