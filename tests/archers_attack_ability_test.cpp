#include "registry_scope.hpp"
#include "unique_era_abilities_registry.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <rex/kernel/init.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>
#include <unique_unit_rules.h>

void ApplyUniqueUnitBaseAttack(PPCRegister& player, PPCRegister& unitType, PPCRegister& value);

namespace
{

namespace abilities = rerevved::unique_era_abilities;

constexpr uint32_t kPlayerEras          = 0x830ECD08;
constexpr uint32_t kPlayerCivilizations = 0x830ECD28;
constexpr uint32_t kBarbarianPlayer     = 0x82F700B0;
constexpr int32_t  kChina               = 0;
constexpr int32_t  kRome                = 1;
constexpr int32_t  kBarbarian           = 7;

struct World
{
    rex::Runtime runtime{ std::filesystem::path{} };

    World()
    {
        REQUIRE(runtime.Setup(rex::RuntimeConfig{ .kernel_init = rex::kernel::InitializeKernel, .tool_mode = true }) == 0);
        constexpr uint32_t allocation = rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit;
        constexpr uint32_t writable   = rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite;
        for (const uint32_t page : { 0x82F70000u, 0x830E0000u })
        {
            auto* heap = runtime.memory()->LookupHeap(page);
            REQUIRE((heap && heap->AllocFixed(page, 0x10000, 0x10000, allocation, writable)));
        }
        Word(kBarbarianPlayer, kBarbarian);
        Player(kChina, CIVILIZATION_CHINESE, UNLOCK_ERA_ANCIENT);
        Player(kRome, CIVILIZATION_ROMAN, UNLOCK_ERA_ANCIENT);
        Player(kBarbarian, CIVILIZATION_CHINESE, UNLOCK_ERA_MODERN);
    }

    void Word(uint32_t address, uint32_t value)
    {
        rex::memory::store_and_swap<uint32_t>(runtime.memory()->TranslateVirtual(address), value);
    }

    void Player(int32_t player, CivilizationId civilization, int32_t era)
    {
        Word(kPlayerCivilizations + static_cast<uint32_t>(player) * 4, static_cast<uint32_t>(civilization));
        Word(kPlayerEras + static_cast<uint32_t>(player) * 4, static_cast<uint32_t>(era));
    }
};

EraAbilityReplacement archersRule(const char* ruleId, UnlockEra cell, CivilizationId civilization = CIVILIZATION_CHINESE)
{
    EraAbilityReplacement rule{};
    rule.structSize = sizeof(rule);
    std::strcpy(rule.providerId, "test.archers");
    std::strcpy(rule.ruleId, ruleId);
    rule.civilization       = civilization;
    rule.unlockEra          = cell;
    rule.replacementAbility = ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK;
    return rule;
}

void publish(const EraAbilityReplacement& rule)
{
    REQUIRE(RegisterEraAbilityReplacement(&rule) == ERA_ABILITIES_OK);
}

int32_t attack(int32_t player, int32_t unitType, int32_t native)
{
    PPCRegister playerRegister{}, unitRegister{}, value{};
    playerRegister.s64 = player;
    unitRegister.s64   = unitType;
    value.s64          = native;
    ApplyUniqueUnitBaseAttack(playerRegister, unitRegister, value);
    CHECK(playerRegister.s64 == player);
    CHECK(unitRegister.s64 == unitType);
    return value.s32;
}

} // namespace

TEST_CASE("archers_attack_ability_native_without_rule", "[ctest][archers-attack-ability]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    World                                      world;
    world.Player(kChina, CIVILIZATION_CHINESE, UNLOCK_ERA_MODERN);
    CHECK(attack(kChina, UNIT_TYPE_ARCHER, 1) == 1);
    CHECK(attack(kChina, UNIT_TYPE_CROSSBOW_ARCHER, 3) == 3);
    CHECK_FALSE(abilities::IsAbilityActiveForPlayer(kChina, ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK));
}

TEST_CASE("archers_attack_ability_adds_one_for_archers_only", "[ctest][archers-attack-ability]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    World                                      world;
    publish(archersRule("china-ancient", UNLOCK_ERA_ANCIENT));

    CHECK(attack(kChina, UNIT_TYPE_ARCHER, 1) == 2);
    CHECK(attack(kChina, UNIT_TYPE_CROSSBOW_ARCHER, 3) == 4);

    SECTION("other unit types keep the native value")
    {
        for (const int32_t type : { int32_t{ UNIT_TYPE_WARRIOR }, int32_t{ UNIT_TYPE_KNIGHTS }, int32_t{ 8 }, int32_t{ 10 }, int32_t{ 37 } })
        {
            INFO("type " << type);
            CHECK(attack(kChina, type, 3) == 3);
        }
    }

    SECTION("other civilizations keep the native value")
    {
        CHECK(attack(kRome, UNIT_TYPE_ARCHER, 1) == 1);
        CHECK(attack(kRome, UNIT_TYPE_CROSSBOW_ARCHER, 3) == 3);
    }

    SECTION("a zero attack stays non-combat")
    {
        CHECK(attack(kChina, UNIT_TYPE_ARCHER, 0) == 0);
        CHECK(attack(kChina, UNIT_TYPE_CROSSBOW_ARCHER, 0) == 0);
    }

    SECTION("the barbarian player and invalid players are excluded")
    {
        CHECK(attack(kBarbarian, UNIT_TYPE_ARCHER, 1) == 1);
        CHECK(attack(-1, UNIT_TYPE_ARCHER, 1) == 1);
        CHECK(attack(8, UNIT_TYPE_ARCHER, 1) == 1);
    }

    SECTION("the bonus follows the current owner")
    {
        world.Player(kRome, CIVILIZATION_CHINESE, UNLOCK_ERA_ANCIENT);
        CHECK(attack(kRome, UNIT_TYPE_ARCHER, 1) == 2);
    }

    SECTION("removing the rules restores native values")
    {
        abilities::ResetForTests();
        CHECK(attack(kChina, UNIT_TYPE_ARCHER, 1) == 1);
        CHECK(attack(kChina, UNIT_TYPE_CROSSBOW_ARCHER, 3) == 3);
    }
}

TEST_CASE("archers_attack_ability_follows_the_cumulative_era", "[ctest][archers-attack-ability]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    World                                      world;
    publish(archersRule("china-medieval", UNLOCK_ERA_MEDIEVAL));

    struct Case
    {
        int32_t era;
        bool    active;
    };

    // The native lookup clamps the player's era to 0..3 and tests every cell up to it.
    for (const Case entry : { Case{ 0, false }, Case{ 1, true }, Case{ 2, true }, Case{ 3, true }, Case{ 4, true }, Case{ 99, true }, Case{ -1, false } })
    {
        INFO("era " << entry.era);
        world.Player(kChina, CIVILIZATION_CHINESE, entry.era);
        CHECK(abilities::IsAbilityActiveForPlayer(kChina, ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK) == entry.active);
        CHECK(attack(kChina, UNIT_TYPE_ARCHER, 1) == (entry.active ? 2 : 1));
        CHECK(attack(kChina, UNIT_TYPE_CROSSBOW_ARCHER, 3) == (entry.active ? 4 : 3));
    }

    SECTION("a cell held in two eras still adds one")
    {
        publish(archersRule("china-ancient", UNLOCK_ERA_ANCIENT));
        world.Player(kChina, CIVILIZATION_CHINESE, UNLOCK_ERA_MODERN);
        CHECK(attack(kChina, UNIT_TYPE_ARCHER, 1) == 2);
    }

    SECTION("a conflicting second replacement of the cell falls back to native")
    {
        EraAbilityReplacement other = archersRule("china-medieval-other", UNLOCK_ERA_MEDIEVAL);
        other.replacementAbility    = ERA_ABILITY_LITERACY;
        publish(other);
        world.Player(kChina, CIVILIZATION_CHINESE, UNLOCK_ERA_MODERN);
        CHECK(attack(kChina, UNIT_TYPE_ARCHER, 1) == 1);
    }
}

TEST_CASE("archers_attack_ability_applies_once_after_identity_rules", "[ctest][archers-attack-ability]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    World                                      world;
    publish(archersRule("china-ancient", UNLOCK_ERA_ANCIENT));

    const auto scalar = [](const char* ruleId, UnitTypeId type, UnitIdentityId identity, UniqueUnitScalarOperation operation, int32_t value)
    {
        UniqueUnitScalarRule rule{};
        rule.structSize = sizeof(rule);
        std::strcpy(rule.providerId, "test.scalar");
        std::strcpy(rule.ruleId, ruleId);
        rule.civilization = CIVILIZATION_CHINESE;
        rule.baseUnitType = type;
        rule.identity     = identity;
        rule.property     = UNIQUE_UNIT_SCALAR_BASE_ATTACK;
        rule.operation    = operation;
        rule.value        = value;
        REQUIRE(RegisterUniqueUnitScalarRule(&rule) == UNIQUE_UNIT_RULES_OK);
    };
    scalar("archer-add", UNIT_TYPE_ARCHER, UNIT_IDENTITY_CROSSBOW_ARCHER, UNIQUE_UNIT_SCALAR_ADD, 2);
    scalar("crossbow-replace", UNIT_TYPE_CROSSBOW_ARCHER, UNIT_IDENTITY_CHU_KO_NU, UNIQUE_UNIT_SCALAR_REPLACE, 5);

    CHECK(attack(kChina, UNIT_TYPE_ARCHER, 1) == 4);
    CHECK(attack(kChina, UNIT_TYPE_CROSSBOW_ARCHER, 3) == 6);
    CHECK(attack(kChina, UNIT_TYPE_ARCHER, 1) == 4);
}
