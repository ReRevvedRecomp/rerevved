#include "occ_settings.h"
#include "unique_era_abilities_registry.h"

#include <algorithm>
#include <cstdint>

#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace
{

constexpr uint32_t kPlayerEraArray          = 0x830ECD08;
constexpr uint32_t kPlayerCivilizationArray = 0x830ECD28;
constexpr uint32_t kExcludedPlayerWord      = 0x82F700B0;
constexpr int32_t  kPlayerCount             = 8;

bool tryReadGuestWord(uint32_t address, uint32_t& value)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory)
    {
        return false;
    }
    auto* heap = memory->LookupHeap(address);
    if (!heap || heap->QueryRangeAccess(address, address + 3) ==
                     rex::memory::PageAccess::kNoAccess)
    {
        return false;
    }
    const auto* source = memory->TranslateVirtual<const uint8_t*>(address);
    value              = (uint32_t{ source[0] } << 24) |
                         (uint32_t{ source[1] } << 16) |
                         (uint32_t{ source[2] } << 8) | uint32_t{ source[3] };
    return true;
}

constexpr int32_t kHorsebackRidingTechnologyId = 4;

// The retail UEA 57 branch is unreachable because 57 is absent from the
// retail table. ABI 2 reuses only its grant scaffold and keeps 57 invalid.
constexpr int32_t kMonarchyOwnershipOffset        = 72;
constexpr int32_t kHorsebackRidingOwnershipOffset = 16;

} // namespace

namespace rerevved::unique_era_abilities
{

bool IsAbilityActiveForPlayer(int32_t player, EraAbilityId ability)
{
    uint32_t excluded     = 0;
    uint32_t civilization = 0;
    uint32_t era          = 0;
    if (player < 0 || player >= kPlayerCount ||
        !tryReadGuestWord(kExcludedPlayerWord, excluded) ||
        static_cast<int32_t>(excluded) == player ||
        !tryReadGuestWord(kPlayerCivilizationArray +
                              static_cast<uint32_t>(player) * sizeof(uint32_t),
                          civilization) ||
        civilization >= CIVILIZATION_COUNT ||
        !tryReadGuestWord(kPlayerEraArray +
                              static_cast<uint32_t>(player) * sizeof(uint32_t),
                          era))
    {
        return false;
    }

    const UnlockEra lastEra = std::clamp<int32_t>(
        static_cast<int32_t>(era), UNLOCK_ERA_ANCIENT, UNLOCK_ERA_MODERN);
    const auto policy = occ::ForGame();
    for (UnlockEra cell = UNLOCK_ERA_ANCIENT; cell <= lastEra; ++cell)
    {
        // The placeholder only types the query; a replaced cell ignores it and
        // no retail ID equals a synthetic one.
        EraAbilityCellEvaluation evaluation{};
        if (TryEvaluate(static_cast<CivilizationId>(civilization),
                        cell,
                        ERA_ABILITY_ROADS_HALF_COST,
                        evaluation) &&
            occ::EffectiveEraAbility(*policy,
                                     static_cast<CivilizationId>(civilization),
                                     cell,
                                     evaluation.effectiveAbility) == ability)
        {
            return true;
        }
    }
    return false;
}

} // namespace rerevved::unique_era_abilities

void ApplyUniqueEraAbilityCell(PPCRegister& cellOffset,
                               PPCRegister& unlockEra,
                               PPCRegister& nativeAbility)
{
    if ((cellOffset.u32 & 3u) != 0 ||
        unlockEra.s32 < UNLOCK_ERA_ANCIENT ||
        unlockEra.s32 > UNLOCK_ERA_MODERN)
    {
        return;
    }

    const uint32_t wordIndex = cellOffset.u32 / sizeof(uint32_t);
    if (wordIndex < static_cast<uint32_t>(unlockEra.s32))
    {
        return;
    }
    const uint32_t civilizationWord =
        wordIndex - static_cast<uint32_t>(unlockEra.s32);
    if ((civilizationWord & 3u) != 0)
    {
        return;
    }

    const auto civilization = static_cast<CivilizationId>(
        civilizationWord / 4u);
    EraAbilityCellEvaluation evaluation{};
    if (rerevved::unique_era_abilities::TryEvaluate(civilization,
                                                    unlockEra.s32,
                                                    nativeAbility.s32,
                                                    evaluation))
    {
        nativeAbility.s64 = rerevved::occ::EffectiveEraAbility(
            *rerevved::occ::ForGame(), civilization, unlockEra.s32, evaluation.effectiveAbility);
    }
}

void ApplyBarbarianVillageCityReplacement(PPCRegister& civilization)
{
    if (civilization.s32 != CIVILIZATION_MONGOLIAN)
    {
        return;
    }

    EraAbilityCellEvaluation evaluation{};
    if (rerevved::unique_era_abilities::TryEvaluate(
            CIVILIZATION_MONGOLIAN,
            UNLOCK_ERA_ANCIENT,
            ERA_ABILITY_BARBARIAN_VILLAGES_BECOME_CITIES,
            evaluation) &&
        rerevved::occ::EffectiveEraAbility(
            *rerevved::occ::ForGame(), CIVILIZATION_MONGOLIAN, UNLOCK_ERA_ANCIENT, evaluation.effectiveAbility) !=
            ERA_ABILITY_BARBARIAN_VILLAGES_BECOME_CITIES)
    {
        // This native effect hard-codes civilization 14 instead of querying
        // UEA 40. A non-civilization value selects its ordinary reward path.
        civilization.s64 = CIVILIZATION_UNKNOWN;
    }
}

void BeginHorsebackRidingOwnershipCheck(PPCRegister& ownershipBase)
{
    ownershipBase.s64 -=
        kMonarchyOwnershipOffset - kHorsebackRidingOwnershipOffset;
}

void EndHorsebackRidingOwnershipCheck(PPCRegister& ownershipBase)
{
    ownershipBase.s64 +=
        kMonarchyOwnershipOffset - kHorsebackRidingOwnershipOffset;
}

void SelectHorsebackRidingAbility(PPCRegister& ability)
{
    ability.s64 =
        ERA_ABILITY_KNOWLEDGE_OF_HORSEBACK_RIDING;
}

void SelectHorsebackRidingTechnology(PPCRegister& technology)
{
    technology.s64 = kHorsebackRidingTechnologyId;
}
