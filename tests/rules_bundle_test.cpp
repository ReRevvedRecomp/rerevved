#include "building_effect_rules_registry.h"
#include "nation_select_text_registry.h"
#include "preparation_failure.hpp"
#include "registry_scope.hpp"
#include "rules_bundle.h"
#include "rules_fixtures.hpp"
#include "terrain_yield_rules_registry.h"
#include "unique_era_abilities_registry.h"
#include "unique_unit_rules_registry.h"
#include "unit_combat_rules_registry.h"
#include "unit_effect_rules_registry.h"
#include "unit_movement_rules_registry.h"
#include "unit_production_cost_rules_registry.h"
#include "wonder_effect_rules_registry.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace rerevved;
using namespace rerevved::rules_bundle;
using namespace rerevved::tests::rules_fixtures;

namespace
{

void checkFixtureBuilders()
{
    const auto bundle = fixtures();
    UNSCOPED_INFO("thirteen non-Building/Wonder declarations");
    REQUIRE(bundle.rules.size() == 13);
    size_t index = 0;
    {
        const auto&      native = std::get<TerrainYieldRule>(bundle.rules[index++].request);
        TerrainYieldRule built{};
        UNSCOPED_INFO("terrain builder");
        REQUIRE(BuildTerrainYieldRule({ native.providerId, native.ruleId },
                                      "hill",
                                      "production",
                                      "add",
                                      1,
                                      built) == 0);
        UNSCOPED_INFO("complete native request mismatch");
        REQUIRE(std::memcmp(&built, &native, sizeof(built)) == 0);
    }
    for (bool defense : { false, true })
    {
        const auto&    native = std::get<UnitCombatRule>(bundle.rules[index++].request);
        UnitCombatRule built{};
        UNSCOPED_INFO("combat builder");
        REQUIRE(BuildUnitCombatRule({ native.providerId, native.ruleId },
                                    { "aztec", "warrior", "jaguar_warrior" },
                                    "forest",
                                    defense ? "defense" : "attack",
                                    50,
                                    built) == 0);
        UNSCOPED_INFO("complete native request mismatch");
        REQUIRE(std::memcmp(&built, &native, sizeof(built)) == 0);
    }
    auto unitText = [&](UnitSelectors tokens)
    {
        const auto&          native = std::get<NationSelectTextRule>(bundle.rules[index++].request);
        NationSelectTextRule built{};
        UNSCOPED_INFO("unit text builder");
        REQUIRE(BuildNationSelectTextRule({ native.providerId, native.ruleId },
                                          { "unique_unit", tokens.civilization, {}, {}, tokens.baseUnitType, tokens.identity, "unit" },
                                          native.text,
                                          built) == 0);
        UNSCOPED_INFO("complete native request mismatch");
        REQUIRE(std::memcmp(&built, &native, sizeof(built)) == 0);
    };
    unitText({ "aztec", "warrior", "jaguar_warrior" });
    {
        const auto&          native = std::get<UniqueUnitScalarRule>(bundle.rules[index++].request);
        UniqueUnitScalarRule built{};
        UNSCOPED_INFO("scalar builder");
        REQUIRE(BuildUniqueUnitScalarRule({ native.providerId, native.ruleId },
                                          { "roman", "knights", "cataphract" },
                                          "base_defense",
                                          "add",
                                          1,
                                          built) == 0);
        UNSCOPED_INFO("complete native request mismatch");
        REQUIRE(std::memcmp(&built, &native, sizeof(built)) == 0);
    }
    unitText({ "roman", "knights", "cataphract" });
    {
        const auto&      native = std::get<UnitMovementRule>(bundle.rules[index++].request);
        UnitMovementRule built{};
        UNSCOPED_INFO("movement builder");
        REQUIRE(BuildUnitMovementRule({ native.providerId, native.ruleId },
                                      { "mongolian", "horsemen", "keshik" },
                                      1,
                                      built) == 0);
        UNSCOPED_INFO("complete native request mismatch");
        REQUIRE(std::memcmp(&built, &native, sizeof(built)) == 0);
    }
    unitText({ "mongolian", "horsemen", "keshik" });
    {
        const auto&    native = std::get<UnitEffectRule>(bundle.rules[index++].request);
        UnitEffectRule built{};
        UNSCOPED_INFO("effect builder");
        REQUIRE(BuildUnitEffectRule({ native.providerId, native.ruleId },
                                    { "greek", "phalanx", "hoplite" },
                                    "creation_loyalty",
                                    built) == 0);
        UNSCOPED_INFO("complete native request mismatch");
        REQUIRE(std::memcmp(&built, &native, sizeof(built)) == 0);
    }
    {
        const auto&            native = std::get<UnitProductionCostRule>(bundle.rules[index++].request);
        UnitProductionCostRule built{};
        UNSCOPED_INFO("cost builder");
        REQUIRE(BuildUnitProductionCostRule({ native.providerId, native.ruleId },
                                            { "greek", "phalanx", "hoplite" },
                                            -30,
                                            built) == 0);
        UNSCOPED_INFO("complete native request mismatch");
        REQUIRE(std::memcmp(&built, &native, sizeof(built)) == 0);
    }
    unitText({ "greek", "phalanx", "hoplite" });
    {
        const auto&           native = std::get<EraAbilityReplacement>(bundle.rules[index++].request);
        EraAbilityReplacement built{};
        UNSCOPED_INFO("era builder");
        REQUIRE(BuildEraTechnologyAbility({ native.providerId, native.ruleId },
                                          "mongolian",
                                          "ancient",
                                          "horseback_riding",
                                          built) == 0);
        UNSCOPED_INFO("complete native request mismatch");
        REQUIRE(std::memcmp(&built, &native, sizeof(built)) == 0);
    }
    {
        const auto&          native = std::get<NationSelectTextRule>(bundle.rules[index++].request);
        NationSelectTextRule built{};
        UNSCOPED_INFO("era text builder");
        REQUIRE(BuildNationSelectTextRule({ native.providerId, native.ruleId },
                                          { "era_ability", "mongolian", "ancient", "knowledge_of_horseback_riding", {}, {}, {} },
                                          native.text,
                                          built) == 0);
        UNSCOPED_INFO("complete native request mismatch");
        REQUIRE(std::memcmp(&built, &native, sizeof(built)) == 0);
    }
}

void TestParity()
{
    auto bundle = fixtures();
    for (const auto& entry : bundle.rules)
    {
        std::visit([](const auto& rule)
                   {
                       using T = std::decay_t<decltype(rule)>;
                       if constexpr (std::is_same_v<T, TerrainYieldRule>)
                       {
                           T normalized{};
                           UNSCOPED_INFO("normalize fixture");
                           REQUIRE(terrain_yield_rules::NormalizeRequest(&rule, normalized) == 0);
                           UNSCOPED_INFO("normalized fixture parity");
                           REQUIRE(std::memcmp(&rule, &normalized, sizeof(T)) == 0);
                           UNSCOPED_INFO("native registration");
                           REQUIRE(RegisterTerrainYieldRule(&rule) == 0);
                       }
                       else if constexpr (std::is_same_v<T, UnitCombatRule>)
                       {
                           T normalized{};
                           UNSCOPED_INFO("normalize fixture");
                           REQUIRE(unit_combat_rules::NormalizeRequest(&rule, normalized) == 0);
                           UNSCOPED_INFO("normalized fixture parity");
                           REQUIRE(std::memcmp(&rule, &normalized, sizeof(T)) == 0);
                           UNSCOPED_INFO("native registration");
                           REQUIRE(RegisterUnitCombatRule(&rule) == 0);
                       }
                       else if constexpr (std::is_same_v<T, UniqueUnitScalarRule>)
                       {
                           T normalized{};
                           UNSCOPED_INFO("normalize fixture");
                           REQUIRE(unique_unit_rules::NormalizeRequest(&rule, normalized) == 0);
                           UNSCOPED_INFO("normalized fixture parity");
                           REQUIRE(std::memcmp(&rule, &normalized, sizeof(T)) == 0);
                           UNSCOPED_INFO("native registration");
                           REQUIRE(RegisterUniqueUnitScalarRule(&rule) == 0);
                       }
                       else if constexpr (std::is_same_v<T, UnitMovementRule>)
                       {
                           T normalized{};
                           UNSCOPED_INFO("normalize fixture");
                           REQUIRE(unit_movement_rules::NormalizeRequest(&rule, normalized) == 0);
                           UNSCOPED_INFO("normalized fixture parity");
                           REQUIRE(std::memcmp(&rule, &normalized, sizeof(T)) == 0);
                           UNSCOPED_INFO("native registration");
                           REQUIRE(RegisterUnitMovementRule(&rule) == 0);
                       }
                       else if constexpr (std::is_same_v<T, UnitEffectRule>)
                       {
                           T normalized{};
                           UNSCOPED_INFO("normalize fixture");
                           REQUIRE(unit_effect_rules::NormalizeRequest(&rule, normalized) == 0);
                           UNSCOPED_INFO("normalized fixture parity");
                           REQUIRE(std::memcmp(&rule, &normalized, sizeof(T)) == 0);
                           UNSCOPED_INFO("native registration");
                           REQUIRE(RegisterUnitEffectRule(&rule) == 0);
                       }
                       else if constexpr (std::is_same_v<T, UnitProductionCostRule>)
                       {
                           T normalized{};
                           UNSCOPED_INFO("normalize fixture");
                           REQUIRE(unit_production_cost_rules::NormalizeRequest(&rule, normalized) == 0);
                           UNSCOPED_INFO("normalized fixture parity");
                           REQUIRE(std::memcmp(&rule, &normalized, sizeof(T)) == 0);
                           UNSCOPED_INFO("native registration");
                           REQUIRE(RegisterUnitProductionCostRule(&rule) == 0);
                       }
                       else if constexpr (std::is_same_v<T, EraAbilityReplacement>)
                       {
                           T normalized{};
                           UNSCOPED_INFO("normalize fixture");
                           REQUIRE(unique_era_abilities::NormalizeRequest(&rule, normalized) == 0);
                           UNSCOPED_INFO("normalized fixture parity");
                           REQUIRE(std::memcmp(&rule, &normalized, sizeof(T)) == 0);
                           UNSCOPED_INFO("native registration");
                           REQUIRE(RegisterEraAbilityReplacement(&rule) == 0);
                       }
                       else if constexpr (std::is_same_v<T, NationSelectTextRule>)
                       {
                           T normalized{};
                           UNSCOPED_INFO("normalize fixture");
                           REQUIRE(nation_select_text::NormalizeRequest(&rule, normalized) == 0);
                           UNSCOPED_INFO("normalized fixture parity");
                           REQUIRE(std::memcmp(&rule, &normalized, sizeof(T)) == 0);
                           UNSCOPED_INFO("native registration");
                           REQUIRE(RegisterNationSelectTextRule(&rule) == 0);
                       }
                   },
                   entry.request);
    }
    const auto native = snapshot();
    reset();
    UNSCOPED_INFO("bundle publication");
    REQUIRE(PublishRulesBundle(bundle).published);
    UNSCOPED_INFO("batch differs from single-rule registrations");
    REQUIRE(snapshot() == native);
}

void checkFailure(const RulesBundle& bundle, size_t index, Domain domain, int32_t code, const std::string& before)
{
    const auto result = PublishRulesBundle(bundle);
    UNSCOPED_INFO("expected rejection");
    REQUIRE(!result.published);
    UNSCOPED_INFO("wrong original bundle index");
    REQUIRE(result.bundleIndex == index);
    UNSCOPED_INFO("wrong domain/result");
    REQUIRE((result.domain == domain && result.nativeResult == code));
    const auto& input = *std::find_if(bundle.rules.begin(), bundle.rules.end(), [&](const auto& entry)
                                      {
                                          return entry.bundleIndex == index;
                                      });
    std::visit([&](const auto& rule)
               {
                   UNSCOPED_INFO("wrong failing rule ID");
                   REQUIRE(std::strcmp(result.ruleId, rule.ruleId) == 0);
               },
               input.request);
    UNSCOPED_INFO("failed bundle changed a registry");
    REQUIRE(snapshot() == before);
}

void TestRollback()
{
    auto        bundle = fixtures();
    RulesBundle earlier{ { bundle.rules.front() } };
    UNSCOPED_INFO("earlier bundle");
    REQUIRE(PublishRulesBundle(earlier).published);
    const auto before                                                         = snapshot();
    auto       invalid                                                        = bundle;
    std::get<NationSelectTextRule>(invalid.rules.back().request).baseUnitType = UNIT_TYPE_WARRIOR;
    checkFailure(invalid, 13, Domain::NationSelectTextRule, NATION_SELECT_TEXT_ERR_INVALID_ARGUMENT, before);
    invalid                                                            = bundle;
    std::get<NationSelectTextRule>(invalid.rules[3].request).unlockEra = UNLOCK_ERA_ANCIENT;
    checkFailure(invalid, 4, Domain::NationSelectTextRule, NATION_SELECT_TEXT_ERR_INVALID_ARGUMENT, before);

    for (size_t target : { size_t{ 3 }, size_t{ 9 } })
    {
        reset();
        UNSCOPED_INFO("earlier bundle conflict case");
        REQUIRE(PublishRulesBundle(earlier).published);
        auto existing = bundle.rules[target];
        std::visit([](auto& rule)
                   {
                       using T = std::decay_t<decltype(rule)>;
                       if constexpr (std::is_same_v<T, NationSelectTextRule>)
                       {
                           rule.text[0] = 'X';
                       }
                       if constexpr (std::is_same_v<T, UnitProductionCostRule>)
                       {
                           rule.percentageDelta = -20;
                       }
                   },
                   existing.request);
        UNSCOPED_INFO("conflict seed");
        REQUIRE(PublishRulesBundle({ { existing } }).published);
        const auto seeded = snapshot();
        checkFailure(bundle, target + 1, target == 3 ? Domain::NationSelectTextRule : Domain::UnitProductionCostRule, target == 3 ? int32_t{ NATION_SELECT_TEXT_ERR_DUPLICATE_RULE_ID } : int32_t{ UNIT_PRODUCTION_COST_RULES_ERR_DUPLICATE_RULE_ID }, seeded);
        auto internal        = bundle;
        existing.bundleIndex = 71;
        internal.rules.push_back(existing);
        reset();
        const auto empty = snapshot();
        checkFailure(internal, 71, target == 3 ? Domain::NationSelectTextRule : Domain::UnitProductionCostRule, target == 3 ? int32_t{ NATION_SELECT_TEXT_ERR_DUPLICATE_RULE_ID } : int32_t{ UNIT_PRODUCTION_COST_RULES_ERR_DUPLICATE_RULE_ID }, empty);
    }
    reset();
    UNSCOPED_INFO("earlier before invalid");
    REQUIRE(PublishRulesBundle(earlier).published);
    UNSCOPED_INFO("invalid later bundle");
    REQUIRE(!PublishRulesBundle(invalid).published);
    UNSCOPED_INFO("valid bundle after failure");
    REQUIRE(PublishRulesBundle(bundle).published);
}

void dirtyTails(IndexedRequest& entry)
{
    std::visit([](auto& rule)
               {
                   rule.structSize += 16;
                   std::memset(rule.providerId + std::strlen(rule.providerId) + 1, 'x', sizeof(rule.providerId) - std::strlen(rule.providerId) - 1);
                   std::memset(rule.ruleId + std::strlen(rule.ruleId) + 1, 'y', sizeof(rule.ruleId) - std::strlen(rule.ruleId) - 1);
                   if constexpr (std::is_same_v<std::decay_t<decltype(rule)>, NationSelectTextRule>)
                   {
                       std::memset(rule.text + std::strlen(rule.text) + 1, 'z', sizeof(rule.text) - std::strlen(rule.text) - 1);
                   }
               },
               entry.request);
}

void TestReplay()
{
    auto bundle    = fixtures();
    auto duplicate = bundle;
    for (auto entry : bundle.rules)
    {
        dirtyTails(entry);
        entry.bundleIndex += 100;
        duplicate.rules.push_back(entry);
    }
    UNSCOPED_INFO("normalized in-bundle duplicate");
    REQUIRE(PublishRulesBundle(duplicate).published);
    const auto before = snapshot();
    UNSCOPED_INFO("identical replay");
    REQUIRE(PublishRulesBundle(bundle).published);
    UNSCOPED_INFO("replay added entries");
    REQUIRE(snapshot() == before);
    std::reverse(duplicate.rules.begin(), duplicate.rules.end());
    UNSCOPED_INFO("reversed replay");
    REQUIRE(PublishRulesBundle(duplicate).published);
    UNSCOPED_INFO("reversed replay changed payloads");
    REQUIRE(snapshot() == before);
}

RulesBundle renamed(RulesBundle bundle, const std::string& provider)
{
    for (auto& entry : bundle.rules)
    {
        std::visit([&](auto& rule)
                   {
                       std::memset(rule.providerId, 0, sizeof(rule.providerId));
                       UNSCOPED_INFO("provider test length");
                       REQUIRE(provider.size() < sizeof(rule.providerId));
                       std::memcpy(rule.providerId, provider.data(), provider.size());
                   },
                   entry.request);
    }
    return bundle;
}

void TestAllocation()
{
    auto base = fixtures();
    UNSCOPED_INFO("allocation baseline");
    REQUIRE(PublishRulesBundle(base).published);
    const auto before   = snapshot();
    auto       bundle   = renamed(base, "allocation");
    size_t     failures = 0;
    for (int64_t step = 0; step < 1000; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(bundle);
        }();
        if (result.published)
        {
            UNSCOPED_INFO("unexpected preparation checkpoint coverage");
            REQUIRE(failures == 55);
            UNSCOPED_INFO("successful allocation trial did not publish");
            REQUIRE(snapshot() != before);
            UNSCOPED_INFO("earlier bundle survived");
            REQUIRE(PublishRulesBundle(base).published);
            return;
        }
        ++failures;
        UNSCOPED_INFO("allocation locator");
        REQUIRE((result.bundleIndex >= 1 && result.bundleIndex <= 13));
        std::visit([&](const auto& rule)
                   {
                       UNSCOPED_INFO("allocation rule locator");
                       REQUIRE(std::strcmp(result.ruleId, rule.ruleId) == 0);
                   },
                   bundle.rules[result.bundleIndex - 1].request);
        UNSCOPED_INFO("allocation native internal error");
        REQUIRE(result.nativeResult == -13);
        UNSCOPED_INFO("allocation failure changed registries");
        REQUIRE(snapshot() == before);
    }
    UNSCOPED_INFO("allocation loop never succeeded");
    REQUIRE(false);
}

BuildingEffectRuleV2 libraryRule(const char* provider, const char* id, int32_t amount)
{
    BuildingEffectRuleV2 rule{};
    rule.structSize = sizeof(rule);
    std::memcpy(rule.providerId, provider, std::strlen(provider));
    std::memcpy(rule.ruleId, id, std::strlen(id));
    rule.effect = BUILDING_EFFECT_CHINESE_LIBRARY_FIXED_GOLD;
    rule.amount = amount;
    return rule;
}

void TestBuildingEffect()
{
    reset();
    auto bundle = fixtures();
    bundle.rules.push_back({ 14, libraryRule("aeshur.library", "gold", 2) });
    UNSCOPED_INFO("Building effect publishes with the other domains");
    REQUIRE(PublishRulesBundle(bundle).published);
    int32_t amount = 0;
    UNSCOPED_INFO("Building effect retained");
    REQUIRE((building_effect_rules::RuleCount() == 1 && building_effect_rules::TryGetEffectiveAmount(amount) && amount == 2));
    const auto published = snapshot();
    UNSCOPED_INFO("identical replay is idempotent");
    REQUIRE((PublishRulesBundle(bundle).published && snapshot() == published));

    auto dirty = bundle.rules.back();
    dirtyTails(dirty);
    UNSCOPED_INFO("dirty ID tails normalize to the retained identity");
    REQUIRE((PublishRulesBundle({ { dirty } }).published && snapshot() == published));

    TerrainYieldRule extraTerrain{};
    UNSCOPED_INFO("extra terrain fixture");
    REQUIRE(BuildTerrainYieldRule({ "aeshur.extra", "hill" }, "hill", "production", "add", 3, extraTerrain) == 0);
    for (const auto& [conflicting, code] : { std::pair<IndexedRequest, int32_t>{ { 2, libraryRule("aeshur.library", "gold", 3) }, BUILDING_EFFECT_RULES_ERR_CONFLICT },
                                             std::pair<IndexedRequest, int32_t>{ { 2, libraryRule("aeshur.other", "gold", std::numeric_limits<int32_t>::max()) }, BUILDING_EFFECT_RULES_ERR_INVALID_ARGUMENT } })
    {
        RulesBundle failing{ { { 1, extraTerrain }, conflicting } };
        checkFailure(failing, 2, Domain::BuildingEffectRule, code, published);
    }

    RulesBundle composed{ { { 1, libraryRule("aeshur.other", "gold", -5) }, { 2, libraryRule("aeshur.third", "gold", 7) } } };
    UNSCOPED_INFO("distinct identities compose");
    REQUIRE(PublishRulesBundle(composed).published);
    UNSCOPED_INFO("additive composition");
    REQUIRE((building_effect_rules::RuleCount() == 3 && building_effect_rules::TryGetEffectiveAmount(amount) && amount == 4));

    reset();
    UNSCOPED_INFO("earlier Building effect");
    REQUIRE(PublishRulesBundle({ { { 1, libraryRule("aeshur.library", "gold", 2) } } }).published);
    const auto  before = snapshot();
    RulesBundle atomic{ { { 1, extraTerrain }, { 2, libraryRule("aeshur.fresh", "gold", 1) } } };
    for (int64_t step = 0; step < 200; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(atomic);
        }();
        if (result.published)
        {
            UNSCOPED_INFO("allocation sweep eventually publishes both domains");
            REQUIRE((snapshot() != before && building_effect_rules::TryGetEffectiveAmount(amount) && amount == 3));
            return;
        }
        UNSCOPED_INFO("allocation failure result");
        REQUIRE(result.nativeResult == BUILDING_EFFECT_RULES_ERR_INTERNAL);
        UNSCOPED_INFO("allocation failure left a partial publication");
        REQUIRE(snapshot() == before);
    }
    UNSCOPED_INFO("Building effect allocation sweep never succeeded");
    REQUIRE(false);
}

WonderEffectRuleV2 wonderRule(const char* provider, const char* id, int32_t effect, int32_t amount)
{
    WonderEffectRuleV2 rule{};
    rule.structSize = sizeof(rule);
    std::memcpy(rule.providerId, provider, std::strlen(provider));
    std::memcpy(rule.ruleId, id, std::strlen(id));
    rule.effect = effect;
    rule.amount = amount;
    return rule;
}

void TestWonderEffect()
{
    reset();
    auto bundle = fixtures();
    bundle.rules.push_back({ 14, libraryRule("aeshur.library", "gold", 2) });
    bundle.rules.push_back({ 15, wonderRule("aeshur.stonehenge", "religion", WONDER_EFFECT_STONEHENGE_RELIGION, 0) });
    UNSCOPED_INFO("Wonder effect publishes with the other domains");
    REQUIRE(PublishRulesBundle(bundle).published);
    UNSCOPED_INFO("Wonder and Building effects retained");
    REQUIRE((wonder_effect_rules::RuleCount() == 1 && wonder_effect_rules::IsStonehengeReligionActive() && building_effect_rules::RuleCount() == 1));
    const auto published = snapshot();
    UNSCOPED_INFO("identical replay is idempotent");
    REQUIRE((PublishRulesBundle(bundle).published && snapshot() == published));

    auto dirty = bundle.rules.back();
    dirtyTails(dirty);
    UNSCOPED_INFO("dirty ID tails normalize to the retained identity");
    REQUIRE((PublishRulesBundle({ { dirty } }).published && snapshot() == published));

    TerrainYieldRule extraTerrain{};
    UNSCOPED_INFO("extra terrain fixture");
    REQUIRE(BuildTerrainYieldRule({ "aeshur.extra", "hill" }, "hill", "production", "add", 3, extraTerrain) == 0);
    const std::pair<WonderEffectRuleV2, int32_t> failures[] = {
        { wonderRule("aeshur.stonehenge", "religion-culture", WONDER_EFFECT_STONEHENGE_RELIGION_CULTURE, 5), WONDER_EFFECT_RULES_ERR_UNAVAILABLE },
        { wonderRule("aeshur.stonehenge", "religion", WONDER_EFFECT_STONEHENGE_RELIGION_CULTURE, 0), WONDER_EFFECT_RULES_ERR_UNAVAILABLE },
        { wonderRule("aeshur.stonehenge", "religion", WONDER_EFFECT_STONEHENGE_RELIGION, 1), WONDER_EFFECT_RULES_ERR_INVALID_ARGUMENT },
        { wonderRule("aeshur.fresh", "religion", 3, 0), WONDER_EFFECT_RULES_ERR_INVALID_ARGUMENT },
    };
    for (const auto& [failing, code] : failures)
    {
        RulesBundle mixed{ { { 1, extraTerrain }, { 2, libraryRule("aeshur.fresh", "gold", 1) }, { 3, failing } } };
        checkFailure(mixed, 3, Domain::WonderEffectRule, code, published);
    }

    RulesBundle composed{ { { 1, wonderRule("aeshur.other", "religion", WONDER_EFFECT_STONEHENGE_RELIGION, 0) } } };
    UNSCOPED_INFO("distinct identities are retained");
    REQUIRE((PublishRulesBundle(composed).published && wonder_effect_rules::RuleCount() == 2));

    reset();
    UNSCOPED_INFO("earlier Building effect");
    REQUIRE(PublishRulesBundle({ { { 1, libraryRule("aeshur.library", "gold", 2) } } }).published);
    const auto  before = snapshot();
    RulesBundle atomic{ { { 1, extraTerrain }, { 2, wonderRule("aeshur.fresh", "religion", WONDER_EFFECT_STONEHENGE_RELIGION, 0) } } };
    for (int64_t step = 0; step < 200; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(atomic);
        }();
        if (result.published)
        {
            UNSCOPED_INFO("allocation sweep eventually publishes both domains");
            REQUIRE((snapshot() != before && wonder_effect_rules::RuleCount() == 1));
            return;
        }
        UNSCOPED_INFO("allocation failure result");
        REQUIRE(result.nativeResult == WONDER_EFFECT_RULES_ERR_INTERNAL);
        UNSCOPED_INFO("allocation failure left a partial publication");
        REQUIRE(snapshot() == before);
    }
    UNSCOPED_INFO("Wonder effect allocation sweep never succeeded");
    REQUIRE(false);
}

void TestBuilders()
{
    checkFixtureBuilders();
    auto             bundle = fixtures();
    TerrainYieldRule terrain{};
    UNSCOPED_INFO("int32 min");
    REQUIRE((BuildTerrainYieldRule({ "provider", "rule" }, "hill", "production", "add", std::numeric_limits<int32_t>::min(), terrain) == 0 &&
             terrain.value == std::numeric_limits<int32_t>::min()));
    UNSCOPED_INFO("int32 max");
    REQUIRE((BuildTerrainYieldRule({ "provider", "rule" }, "hill", "production", "add", std::numeric_limits<int32_t>::max(), terrain) == 0 &&
             terrain.value == std::numeric_limits<int32_t>::max()));
    const auto original = terrain;
    for (std::string_view token : { "Hill", " hill", "3", "plains", "" })
    {
        UNSCOPED_INFO("unknown token");
        REQUIRE(BuildTerrainYieldRule({ "provider", "rule" }, token, "production", "add", 1, terrain) == TERRAIN_YIELD_RULES_ERR_INVALID_ARGUMENT);
        UNSCOPED_INFO("failed builder changed output");
        REQUIRE(std::memcmp(&terrain, &original, sizeof(terrain)) == 0);
    }
    const std::string longest(63, 'a');
    const std::string oversized(64, 'a');
    const std::string nul("a\0b", 3);
    UNSCOPED_INFO("maximum IDs");
    REQUIRE(BuildTerrainYieldRule({ longest, longest }, "hill", "production", "add", 2, terrain) == 0);
    for (std::string_view id : { std::string_view(oversized), std::string_view(nul), std::string_view("Bad"), std::string_view("") })
    {
        UNSCOPED_INFO("invalid provider ID");
        REQUIRE(BuildTerrainYieldRule({ id, "rule" }, "hill", "production", "add", 1, terrain) != 0);
        UNSCOPED_INFO("invalid rule ID");
        REQUIRE(BuildTerrainYieldRule({ "provider", id }, "hill", "production", "add", 1, terrain) != 0);
    }
    UnitCombatRule combat{};
    UNSCOPED_INFO("editable combat");
    REQUIRE((BuildUnitCombatRule({ "p", "r" }, { "aztec", "warrior", "jaguar_warrior" }, "forest", "attack", 25, combat) == 0 && combat.percentageDelta == 25));
    UNSCOPED_INFO("mismatched selectors");
    REQUIRE(BuildUnitCombatRule({ "p", "r" }, { "roman", "warrior", "jaguar_warrior" }, "forest", "attack", 25, combat) != 0);
    UNSCOPED_INFO("wrong property domain");
    REQUIRE(BuildUnitCombatRule({ "p", "r" }, { "aztec", "warrior", "jaguar_warrior" }, "forest", "base_defense", 25, combat) != 0);
    UnitMovementRule movement{};
    UNSCOPED_INFO("Greek Hoplite selectors");
    REQUIRE((BuildUnitMovementRule({ "p", "r" }, { "greek", "phalanx", "hoplite" }, 1, movement) == 0 &&
             movement.civilization == CIVILIZATION_GREEK && movement.baseUnitType == UNIT_TYPE_PHALANX && movement.identity == UNIT_IDENTITY_HOPLITE));
    for (const UnitSelectors& mismatch : { UnitSelectors{ "roman", "phalanx", "hoplite" }, UnitSelectors{ "greek", "archer", "hoplite" }, UnitSelectors{ "greek", "phalanx", "cataphract" }, UnitSelectors{ "chinese", "archer", "chu_ko_nu" }, UnitSelectors{ "6", "9", "6" } })
    {
        UNSCOPED_INFO("Hoplite outside its Greek Phalanx tuple, and Chu-Ko-Nu outside the Crossbow Archer type");
        REQUIRE(BuildUnitMovementRule({ "p", "r" }, mismatch, 1, movement) != 0);
    }
    UNSCOPED_INFO("the unit-keyed kinds have no token for the added type");
    REQUIRE(BuildUnitMovementRule({ "p", "r" }, { "chinese", "crossbow_archer", "chu_ko_nu" }, 1, movement) != 0);
    UniqueUnitScalarRule scalar{};
    REQUIRE(BuildUniqueUnitScalarRule({ "p", "r" }, { "chinese", "crossbow_archer", "chu_ko_nu" }, "base_attack", "add", 1, scalar) != 0);
    UNSCOPED_INFO("base attack scalar");
    REQUIRE((BuildUniqueUnitScalarRule({ "p", "r" }, { "greek", "phalanx", "hoplite" }, "base_attack", "add", 1, scalar) == 0 &&
             scalar.property == UNIQUE_UNIT_SCALAR_BASE_ATTACK && scalar.operation == UNIQUE_UNIT_SCALAR_ADD && scalar.value == 1));
    UNSCOPED_INFO("combat property in the scalar domain");
    REQUIRE(BuildUniqueUnitScalarRule({ "p", "r" }, { "greek", "phalanx", "hoplite" }, "attack", "add", 1, scalar) != 0);
    NationSelectTextRule text{};
    const TextSelectors  unit{ "unique_unit", "greek", {}, {}, "phalanx", "hoplite", "unit" };
    UNSCOPED_INFO("maximum text");
    REQUIRE(BuildNationSelectTextRule({ "p", "r" }, unit, std::string(255, 'x'), text) == 0);
    for (const auto& invalid : { std::string(256, 'x'), nul, std::string("line\nbreak"), std::string() })
    {
        UNSCOPED_INFO("invalid text");
        REQUIRE(BuildNationSelectTextRule({ "p", "r" }, unit, invalid, text) != 0);
    }
    auto wrong      = unit;
    wrong.unlockEra = "ancient";
    UNSCOPED_INFO("cross-surface fields");
    REQUIRE(BuildNationSelectTextRule({ "p", "r" }, wrong, "text", text) != 0);
    wrong          = { "era_ability", "mongolian", "ancient", "knowledge_of_horseback_riding", {}, {}, {} };
    wrong.identity = "keshik";
    UNSCOPED_INFO("era unit fields");
    REQUIRE(BuildNationSelectTextRule({ "p", "r" }, wrong, "text", text) != 0);
    wrong.identity  = {};
    wrong.unlockEra = "modern";
    UNSCOPED_INFO("unreviewed era");
    REQUIRE(BuildNationSelectTextRule({ "p", "r" }, wrong, "text", text) != 0);
    wrong             = unit;
    wrong.displayForm = "army";
    UNSCOPED_INFO("unreviewed display form");
    REQUIRE(BuildNationSelectTextRule({ "p", "r" }, wrong, "text", text) != 0);

    city_founding_unit::Rule militia;
    std::memset(&militia, 0xFF, sizeof(militia));
    UNSCOPED_INFO("founding builder initializes request");
    REQUIRE((BuildCityFoundingUnitRule({ "test.founding", "militia" }, true, militia) == 0 && militia.structSize == sizeof(militia)));
    for (const int32_t reserved : militia.reserved)
    {
        UNSCOPED_INFO("founding builder clears reserved fields");
        REQUIRE(reserved == 0);
    }
    bundle.rules.push_back({ bundle.rules.size() + 1, militia });

    // Every bundle domain must reject the same malformed native request as Register*.
    for (size_t i = 0; i < bundle.rules.size(); ++i)
    {
        auto invalid = bundle;
        std::visit([](auto& rule)
                   {
                       // The upgrade record has no reserved words; a key on a native icon is its malformed form.
                       if constexpr (requires { rule.reserved; })
                       {
                           rule.reserved[0] = 1;
                       }
                       else
                       {
                           rule.iconKey[0] = 'x';
                       }
                   },
                   invalid.rules[i].request);
        const auto before = snapshot();
        const auto result = PublishRulesBundle(invalid);
        UNSCOPED_INFO("reserved-field validation");
        REQUIRE((!result.published && result.bundleIndex == i + 1));
        UNSCOPED_INFO("validation partially published");
        REQUIRE(snapshot() == before);
    }
}

void TestReaders()
{
    const auto                                  base   = fixtures();
    const std::array<int32_t (*)(uint32_t*), 8> counts = {
        GetTerrainYieldRuleCount, GetUnitCombatRuleCount, GetUniqueUnitScalarRuleCount, GetUnitMovementRuleCount, GetUnitEffectRuleCount, GetUnitProductionCostRuleCount, GetEraAbilityRuleCount, GetNationSelectTextRuleCount
    };
    const std::array<uint32_t, 8> perBundle    = { 1, 2, 1, 1, 1, 1, 1, 5 };
    std::atomic<bool>             stop         = false;
    std::atomic<uint64_t>         observations = 0;
    std::atomic<uint32_t>         ready        = 0;
    // Catch2 assertions stay on this thread; a reader records the first problem.
    std::atomic<int> readerProblem = 0;

    enum ReaderProblem : int
    {
        kNone,
        kCountFailed,
        kPartialRegistry,
        kEvaluationFailed,
        kPartialEvaluation,
    };

    auto note = [&](ReaderProblem problem)
    {
        int expectedProblem = kNone;
        readerProblem.compare_exchange_strong(expectedProblem, problem);
    };
    auto reader = [&]
    {
        ++ready;
        while (!stop.load())
        {
            for (size_t i = 0; i < counts.size(); ++i)
            {
                uint32_t count = 0;
                if (counts[i](&count) != 0)
                {
                    note(kCountFailed);
                }
                else if (count % (perBundle[i] * 3) != 0)
                {
                    note(kPartialRegistry);
                }
            }
            UnitCombatEvaluation evaluation{};
            if (!unit_combat_rules::TryEvaluate(CIVILIZATION_AZTEC, UNIT_TYPE_WARRIOR, UNIT_IDENTITY_JAGUAR_WARRIOR, TERRAIN_FOREST, UNIT_COMBAT_ATTACK, evaluation))
            {
                note(kEvaluationFailed);
            }
            else if (evaluation.additiveCount % 3 != 0)
            {
                note(kPartialEvaluation);
            }
            ++observations;
        }
    };
    std::thread first(reader);
    std::thread second(reader);

    // Joins the readers however this test ends, so a failed REQUIRE cannot
    // leave a joinable std::thread behind.
    struct JoinReaders
    {
        std::atomic<bool>& stop;
        std::thread&       first;
        std::thread&       second;

        ~JoinReaders()
        {
            stop = true;
            if (first.joinable())
            {
                first.join();
            }
            if (second.joinable())
            {
                second.join();
            }
        }
    } joinReaders{ stop, first, second };

    while (ready.load() != 2 || observations.load() == 0)
    {
        std::this_thread::yield();
    }
    for (size_t round = 0; round < 40; ++round)
    {
        RulesBundle bundle;
        for (size_t copy = 0; copy < 3; ++copy)
        {
            auto next = renamed(base, "reader-" + std::to_string(round) + "-" + std::to_string(copy));
            bundle.rules.insert(bundle.rules.end(), next.rules.begin(), next.rules.end());
        }
        UNSCOPED_INFO("concurrent publication");
        REQUIRE(PublishRulesBundle(bundle).published);
    }
    stop = true;
    first.join();
    second.join();
    UNSCOPED_INFO("concurrent reader problem " << readerProblem.load() << " (1 count call, 2 partial registry, 3 evaluation, 4 partial evaluation)");
    CHECK(readerProblem.load() == kNone);
    UNSCOPED_INFO("readers did not run");
    REQUIRE(observations.load() > 0);
    for (size_t i = 0; i < counts.size(); ++i)
    {
        uint32_t count = 0;
        UNSCOPED_INFO("final reader count");
        REQUIRE((counts[i](&count) == 0 && count == perBundle[i] * 120));
    }
}

void TestCityFoundingUnit()
{
    reset();
    const auto existing = fixtures();
    UNSCOPED_INFO("existing kinds before city founding unit");
    REQUIRE(PublishRulesBundle(existing).published);
    const auto               before = snapshot();
    city_founding_unit::Rule militia{};
    UNSCOPED_INFO("founding builder");
    REQUIRE(BuildCityFoundingUnitRule({ "test.founding", "militia" }, true, militia) == 0);
    auto mixed = renamed(existing, "founding.bundle");
    mixed.rules.push_back({ 77, militia });
    bool succeeded = false;
    for (int64_t step = 0; step < 200; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(mixed);
        }();
        if (result.published)
        {
            succeeded = true;
            break;
        }
        UNSCOPED_INFO("Militia preparation failure rolled back every kind");
        REQUIRE((snapshot() == before && !city_founding_unit::IsEnabled()));
    }
    UNSCOPED_INFO("mixed founding bundle eventually publishes");
    REQUIRE((succeeded && city_founding_unit::IsEnabled() && city_founding_unit::RuleCount() == 1));
    const auto accepted = snapshot();
    auto       replay   = mixed;
    dirtyTails(replay.rules.back());
    std::reverse(replay.rules.begin(), replay.rules.end());
    UNSCOPED_INFO("normalized reversed Militia replay preserves all kinds");
    REQUIRE((PublishRulesBundle(replay).published && snapshot() == accepted));
    auto conflict = renamed(existing, "failed.bundle");
    auto other    = militia;
    std::strcpy(other.providerId, "other.founding");
    conflict.rules.push_back({ 78, other });
    checkFailure(conflict, 78, Domain::CityFoundingUnitRule, city_founding_unit::kConflict, accepted);
    other        = militia;
    other.enable = 0;
    checkFailure({ { { 79, other } } }, 79, Domain::CityFoundingUnitRule, city_founding_unit::kConflict, accepted);
    reset();
    auto internal = mixed;
    internal.rules.push_back({ 80, other });
    checkFailure(internal, 80, Domain::CityFoundingUnitRule, city_founding_unit::kConflict, snapshot());
    UNSCOPED_INFO("in-bundle conflict stayed default off");
    REQUIRE(!city_founding_unit::IsEnabled());
    UNSCOPED_INFO("explicit disabled founding rule");
    REQUIRE((PublishRulesBundle({ { { 1, other } } }).published && !city_founding_unit::IsEnabled()));
}

void TestNavalCityAttack()
{
    reset();
    naval_city_attack::Rule built;
    std::memset(&built, 0xFF, sizeof(built));
    UNSCOPED_INFO("naval builder initializes request");
    REQUIRE((BuildNavalCityAttackRule({ "test.naval", "naval-attack" }, built) == 0 && built.structSize == sizeof(built)));
    for (const int32_t reserved : built.reserved)
    {
        UNSCOPED_INFO("naval builder clears reserved fields");
        REQUIRE(reserved == 0);
    }
    naval_city_attack::Rule unchanged = built;
    UNSCOPED_INFO("naval builder rejects an empty rule ID and leaves the output unchanged");
    REQUIRE((BuildNavalCityAttackRule({ "test.naval", "" }, unchanged) == naval_city_attack::kInvalidArgument && std::memcmp(&unchanged, &built, sizeof(built)) == 0));
    UNSCOPED_INFO("naval builder rejects an uppercase provider ID");
    REQUIRE(BuildNavalCityAttackRule({ "Test.naval", "naval-attack" }, unchanged) == naval_city_attack::kInvalidArgument);

    const auto existing = fixtures();
    UNSCOPED_INFO("existing kinds before naval city attack");
    REQUIRE(PublishRulesBundle(existing).published);
    auto mixed = renamed(existing, "naval.bundle");
    UNSCOPED_INFO("a second provider's copies of the existing kinds");
    REQUIRE(PublishRulesBundle(mixed).published);
    const auto before = snapshot();
    mixed.rules.push_back({ 77, built });
    bool succeeded = false;
    for (int64_t step = 0; step < 200; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(mixed);
        }();
        if (result.published)
        {
            succeeded = true;
            break;
        }
        UNSCOPED_INFO("naval preparation failure rolled back every kind");
        REQUIRE((snapshot() == before && !naval_city_attack::IsEnabled()));
    }
    UNSCOPED_INFO("mixed naval bundle eventually publishes");
    REQUIRE((succeeded && naval_city_attack::IsEnabled() && naval_city_attack::RuleCount() == 1));
    const auto accepted = snapshot();
    auto       replay   = mixed;
    dirtyTails(replay.rules.back());
    std::reverse(replay.rules.begin(), replay.rules.end());
    UNSCOPED_INFO("normalized reversed naval replay preserves all kinds");
    REQUIRE((PublishRulesBundle(replay).published && snapshot() == accepted));

    auto second = built;
    std::strcpy(second.ruleId, "naval-attack-2");
    UNSCOPED_INFO("a second naval rule identity coexists");
    REQUIRE((PublishRulesBundle({ { { 1, second } } }).published && naval_city_attack::RuleCount() == 2 && naval_city_attack::IsEnabled()));

    // A replacement transaction removes only its own previous records.
    RulesBundle   previous{ { { 1, built }, { 2, second } } };
    RulesBundle   none;
    PublishResult result;
    auto          prepared = PrepareRulesBundle(none, previous, result);
    UNSCOPED_INFO("clearing the owned naval records");
    REQUIRE(prepared);
    prepared->Commit();
    UNSCOPED_INFO("both naval records cleared and the other kinds kept");
    REQUIRE((!naval_city_attack::IsEnabled() && naval_city_attack::RuleCount() == 0 && snapshot() == before));

    // A retained native record of the same identity is a conflict for a replacement.
    RulesBundle native{ { { 1, built } } };
    REQUIRE(PublishRulesBundle(native).published);
    const auto owned = snapshot();
    UNSCOPED_INFO("replacement refuses an identity it does not own");
    REQUIRE_FALSE(PrepareRulesBundle(native, none, result));
    REQUIRE((result.domain == Domain::NavalCityAttackRule && result.nativeResult == naval_city_attack::kConflict && result.bundleIndex == 1));
    UNSCOPED_INFO("rejected replacement left the retained rule published");
    REQUIRE((snapshot() == owned && naval_city_attack::IsEnabled()));
}

void TestShoreShipAttack()
{
    reset();
    shore_ship_attack::Rule built;
    std::memset(&built, 0xFF, sizeof(built));
    const std::array<std::string_view, 2> units{ "archer", "catapult" };
    UNSCOPED_INFO("shore builder initializes request and maps unit tokens to a mask");
    REQUIRE((BuildShoreShipAttackRule({ "test.shore", "shore-attack" }, units, built) == 0 && built.structSize == sizeof(built)));
    REQUIRE(built.unitMask == ((1u << 9) | (1u << 16)));
    for (const int32_t reserved : built.reserved)
    {
        UNSCOPED_INFO("shore builder clears reserved fields");
        REQUIRE(reserved == 0);
    }

    const std::array<std::pair<std::string_view, int>, 12> tokens{ { { "warrior", 6 }, { "legion", 8 }, { "archer", 9 }, { "riflemen", 10 }, { "modern_infantry", 11 }, { "horsemen", 12 }, { "knights", 13 }, { "tank", 14 }, { "phalanx", 15 }, { "catapult", 16 }, { "cannon", 17 }, { "artillery", 18 } } };
    uint32_t                                               covered = 0;
    for (const auto& [name, type] : tokens)
    {
        const std::array<std::string_view, 1> one{ name };
        shore_ship_attack::Rule               single{};
        UNSCOPED_INFO("token " << name);
        REQUIRE((BuildShoreShipAttackRule({ "test.shore", "one" }, one, single) == 0 && single.unitMask == (1u << type)));
        covered |= single.unitMask;
    }
    REQUIRE(covered == shore_ship_attack::kSupportedUnitMask);

    shore_ship_attack::Rule unchanged = built;
    const auto              rejects   = [&](std::span<const std::string_view> list, const char* provider = "test.shore", const char* id = "shore-attack")
    {
        return BuildShoreShipAttackRule({ provider, id }, list, unchanged) == shore_ship_attack::kInvalidArgument && std::memcmp(&unchanged, &built, sizeof(built)) == 0;
    };
    const std::array<std::string_view, 2> repeated{ "archer", "archer" };
    const std::array<std::string_view, 2> unknown{ "archer", "spy" };
    const std::array<std::string_view, 1> wrongCase{ "Archer" };
    UNSCOPED_INFO("shore builder rejects empty, repeated and unknown units and leaves the output unchanged");
    REQUIRE((rejects({}) && rejects(repeated) && rejects(unknown) && rejects(wrongCase)));
    UNSCOPED_INFO("shore builder rejects an empty rule ID and an uppercase provider ID");
    REQUIRE((rejects(units, "test.shore", "") && rejects(units, "Test.shore")));

    UNSCOPED_INFO("the contract tokens are published for the units field only");
    REQUIRE((IsContractToken("shore_ship_attack", "units", "modern_infantry") && !IsContractToken("shore_ship_attack", "units", "spy") && !IsContractToken("shore_ship_attack", "unit", "archer")));
    REQUIRE(SupportedRuleParameterValues("shore_ship_attack", "units") == "warrior, legion, archer, riflemen, modern_infantry, horsemen, knights, tank, phalanx, catapult, cannon, artillery");
    REQUIRE(SupportedRuleParameterValues("shore_ship_attack", "unit").empty());

    const auto existing = fixtures();
    UNSCOPED_INFO("existing kinds before shore ship attack");
    REQUIRE(PublishRulesBundle(existing).published);
    auto mixed = renamed(existing, "shore.bundle");
    UNSCOPED_INFO("a second provider's copies of the existing kinds");
    REQUIRE(PublishRulesBundle(mixed).published);
    const auto before = snapshot();
    mixed.rules.push_back({ 77, built });
    bool succeeded = false;
    for (int64_t step = 0; step < 200; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(mixed);
        }();
        if (result.published)
        {
            succeeded = true;
            break;
        }
        UNSCOPED_INFO("shore preparation failure rolled back every kind");
        REQUIRE((snapshot() == before && !shore_ship_attack::IsEnabled()));
    }
    UNSCOPED_INFO("mixed shore bundle eventually publishes");
    REQUIRE((succeeded && shore_ship_attack::EffectiveUnitMask() == built.unitMask && shore_ship_attack::RuleCount() == 1));
    const auto accepted = snapshot();
    auto       replay   = mixed;
    dirtyTails(replay.rules.back());
    std::reverse(replay.rules.begin(), replay.rules.end());
    UNSCOPED_INFO("normalized reversed shore replay preserves all kinds");
    REQUIRE((PublishRulesBundle(replay).published && snapshot() == accepted));

    auto second = built;
    std::strcpy(second.ruleId, "shore-attack-2");
    second.unitMask = 1u << 18;
    UNSCOPED_INFO("a second shore rule identity coexists and widens the set");
    REQUIRE((PublishRulesBundle({ { { 1, second } } }).published && shore_ship_attack::RuleCount() == 2 && shore_ship_attack::EffectiveUnitMask() == (built.unitMask | second.unitMask)));

    // A replacement transaction removes only its own previous records.
    RulesBundle   previous{ { { 1, built }, { 2, second } } };
    RulesBundle   none;
    PublishResult result;
    auto          prepared = PrepareRulesBundle(none, previous, result);
    UNSCOPED_INFO("clearing the owned shore records");
    REQUIRE(prepared);
    prepared->Commit();
    UNSCOPED_INFO("both shore records cleared and the other kinds kept");
    REQUIRE((!shore_ship_attack::IsEnabled() && shore_ship_attack::RuleCount() == 0 && snapshot() == before));

    // A retained native record of the same identity is a conflict for a replacement.
    RulesBundle native{ { { 1, built } } };
    REQUIRE(PublishRulesBundle(native).published);
    const auto owned = snapshot();
    UNSCOPED_INFO("replacement refuses an identity it does not own");
    REQUIRE_FALSE(PrepareRulesBundle(native, none, result));
    REQUIRE((result.domain == Domain::ShoreShipAttackRule && result.nativeResult == shore_ship_attack::kConflict && result.bundleIndex == 1));
    UNSCOPED_INFO("rejected replacement left the retained rule published");
    REQUIRE((snapshot() == owned && shore_ship_attack::IsEnabled()));

    auto changed     = built;
    changed.unitMask = 1u << 6;
    UNSCOPED_INFO("a changed unit set under the same identity conflicts");
    const auto conflict = PublishRulesBundle({ { { 5, changed } } });
    REQUIRE((!conflict.published && conflict.domain == Domain::ShoreShipAttackRule && conflict.nativeResult == shore_ship_attack::kConflict && conflict.bundleIndex == 5 && snapshot() == owned));
}

void TestUnitStealth()
{
    reset();
    unit_stealth::Rule built;
    std::memset(&built, 0xFF, sizeof(built));
    const std::array<std::string_view, 2> units{ "submarine", "battleship" };
    const std::array<std::string_view, 1> detectors{ "tank" };
    UNSCOPED_INFO("stealth builder initializes request and maps unit tokens to masks");
    REQUIRE((BuildUnitStealthRule({ "test.stealth", "stealth" }, units, detectors, 2, built) == 0 && built.structSize == sizeof(built)));
    REQUIRE((built.unitMask == ((1u << 19) | (1u << 23)) && built.detectorMask == (1u << 14) && built.movement == 2));
    for (const int32_t reserved : built.reserved)
    {
        UNSCOPED_INFO("stealth builder clears reserved fields");
        REQUIRE(reserved == 0);
    }

    const std::array<std::pair<std::string_view, int>, 14> tokens{ { { "warrior", 6 }, { "legion", 8 }, { "archer", 9 }, { "riflemen", 10 }, { "modern_infantry", 11 }, { "horsemen", 12 }, { "knights", 13 }, { "tank", 14 }, { "phalanx", 15 }, { "catapult", 16 }, { "cannon", 17 }, { "artillery", 18 }, { "submarine", 19 }, { "battleship", 23 } } };
    uint32_t                                               covered = 0;
    for (const auto& [name, type] : tokens)
    {
        const std::array<std::string_view, 1> one{ name };
        unit_stealth::Rule                    single{};
        UNSCOPED_INFO("token " << name);
        REQUIRE((BuildUnitStealthRule({ "test.stealth", "one" }, one, one, 0, single) == 0 && single.unitMask == (1u << type) && single.detectorMask == (1u << type)));
        covered |= single.unitMask;
    }
    REQUIRE(covered == unit_stealth::kSupportedUnitMask);

    unit_stealth::Rule unchanged = built;
    const auto         rejects   = [&](std::span<const std::string_view> list, std::span<const std::string_view> detect, int32_t movement, const char* provider = "test.stealth", const char* id = "stealth")
    {
        return BuildUnitStealthRule({ provider, id }, list, detect, movement, unchanged) == unit_stealth::kInvalidArgument && std::memcmp(&unchanged, &built, sizeof(built)) == 0;
    };
    const std::array<std::string_view, 2> repeated{ "submarine", "submarine" };
    const std::array<std::string_view, 2> unknown{ "submarine", "spy" };
    const std::array<std::string_view, 1> wrongCase{ "Submarine" };
    UNSCOPED_INFO("stealth builder rejects empty, repeated and unknown units and leaves the output unchanged");
    REQUIRE((rejects({}, {}, 0) && rejects(repeated, {}, 0) && rejects(unknown, {}, 0) && rejects(wrongCase, {}, 0)));
    UNSCOPED_INFO("stealth builder rejects bad detectors, movement and identities");
    REQUIRE((rejects(units, repeated, 0) && rejects(units, unknown, 0) && rejects(units, units, -1) && rejects(units, units, 4)));
    REQUIRE((rejects(units, {}, 0, "test.stealth", "") && rejects(units, {}, 0, "Test.stealth")));
    unit_stealth::Rule noDetectors{};
    UNSCOPED_INFO("stealth builder accepts an empty detector list");
    REQUIRE((BuildUnitStealthRule({ "test.stealth", "stealth" }, units, {}, 3, noDetectors) == 0 && noDetectors.detectorMask == 0 && noDetectors.movement == 3));

    UNSCOPED_INFO("the contract tokens are published for units and detectors only");
    REQUIRE((IsContractToken("unit_stealth", "units", "battleship") && IsContractToken("unit_stealth", "detectors", "submarine") && !IsContractToken("unit_stealth", "units", "galley") && !IsContractToken("unit_stealth", "unit", "submarine")));
    REQUIRE(SupportedRuleParameterValues("unit_stealth", "units") == "warrior, legion, archer, riflemen, modern_infantry, horsemen, knights, tank, phalanx, catapult, cannon, artillery, submarine, battleship");
    REQUIRE(SupportedRuleParameterValues("unit_stealth", "detectors") == SupportedRuleParameterValues("unit_stealth", "units"));
    REQUIRE(SupportedRuleParameterValues("unit_stealth", "movement").empty());

    const auto existing = fixtures();
    UNSCOPED_INFO("existing kinds before unit stealth");
    REQUIRE(PublishRulesBundle(existing).published);
    auto mixed = renamed(existing, "stealth.bundle");
    UNSCOPED_INFO("a second provider's copies of the existing kinds");
    REQUIRE(PublishRulesBundle(mixed).published);
    const auto before = snapshot();
    mixed.rules.push_back({ 77, built });
    bool succeeded = false;
    for (int64_t step = 0; step < 200; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(mixed);
        }();
        if (result.published)
        {
            succeeded = true;
            break;
        }
        UNSCOPED_INFO("stealth preparation failure rolled back every kind");
        REQUIRE((snapshot() == before && !unit_stealth::IsEnabled()));
    }
    UNSCOPED_INFO("mixed stealth bundle eventually publishes");
    REQUIRE((succeeded && unit_stealth::EffectiveUnitMask() == built.unitMask && unit_stealth::MovementBonus(19) == 2 && unit_stealth::RuleCount() == 1));
    const auto accepted = snapshot();
    auto       replay   = mixed;
    dirtyTails(replay.rules.back());
    std::reverse(replay.rules.begin(), replay.rules.end());
    UNSCOPED_INFO("normalized reversed stealth replay preserves all kinds");
    REQUIRE((PublishRulesBundle(replay).published && snapshot() == accepted));

    auto second = built;
    std::strcpy(second.ruleId, "stealth-2");
    second.unitMask     = 1u << 6;
    second.detectorMask = 0;
    second.movement     = 1;
    UNSCOPED_INFO("a second stealth rule identity coexists and widens the set");
    REQUIRE((PublishRulesBundle({ { { 1, second } } }).published && unit_stealth::RuleCount() == 2 && unit_stealth::EffectiveUnitMask() == (built.unitMask | second.unitMask) && unit_stealth::MovementBonus(6) == 1));

    // A replacement transaction removes only its own previous records.
    RulesBundle   previous{ { { 1, built }, { 2, second } } };
    RulesBundle   none;
    PublishResult result;
    auto          prepared = PrepareRulesBundle(none, previous, result);
    UNSCOPED_INFO("clearing the owned stealth records");
    REQUIRE(prepared);
    prepared->Commit();
    UNSCOPED_INFO("both stealth records cleared and the other kinds kept");
    REQUIRE((!unit_stealth::IsEnabled() && unit_stealth::RuleCount() == 0 && snapshot() == before));

    // A retained native record of the same identity is a conflict for a replacement.
    RulesBundle native{ { { 1, built } } };
    REQUIRE(PublishRulesBundle(native).published);
    const auto owned = snapshot();
    UNSCOPED_INFO("replacement refuses an identity it does not own");
    REQUIRE_FALSE(PrepareRulesBundle(native, none, result));
    REQUIRE((result.domain == Domain::UnitStealthRule && result.nativeResult == unit_stealth::kConflict && result.bundleIndex == 1));
    UNSCOPED_INFO("rejected replacement left the retained rule published");
    REQUIRE((snapshot() == owned && unit_stealth::IsEnabled()));

    auto changed     = built;
    changed.movement = 0;
    UNSCOPED_INFO("a changed movement under the same identity conflicts");
    const auto conflict = PublishRulesBundle({ { { 5, changed } } });
    REQUIRE((!conflict.published && conflict.domain == Domain::UnitStealthRule && conflict.nativeResult == unit_stealth::kConflict && conflict.bundleIndex == 5 && snapshot() == owned));
}

void TestNavalAirRank()
{
    reset();
    naval_air_rank::Rule built;
    std::memset(&built, 0xFF, sizeof(built));
    UNSCOPED_INFO("rank builder initializes request");
    REQUIRE((BuildNavalAirRankRule({ "test.rank", "rank-gain" }, {}, built) == 0 && built.structSize == sizeof(built) && built.classMask == naval_air_rank::kClassAll));
    for (const int32_t reserved : built.reserved)
    {
        UNSCOPED_INFO("rank builder clears reserved fields");
        REQUIRE(reserved == 0);
    }
    naval_air_rank::Rule unchanged = built;
    UNSCOPED_INFO("rank builder rejects an empty rule ID and leaves the output unchanged");
    REQUIRE((BuildNavalAirRankRule({ "test.rank", "" }, {}, unchanged) == naval_air_rank::kInvalidArgument && std::memcmp(&unchanged, &built, sizeof(built)) == 0));
    UNSCOPED_INFO("rank builder rejects an uppercase provider ID");
    REQUIRE(BuildNavalAirRankRule({ "Test.rank", "rank-gain" }, {}, unchanged) == naval_air_rank::kInvalidArgument);
    const std::string_view plane[]    = { "plane" };
    const std::string_view both[]     = { "plane", "ship" };
    const std::string_view repeated[] = { "ship", "ship" };
    const std::string_view unknown[]  = { "boat" };
    UNSCOPED_INFO("rank builder maps class tokens to the class mask");
    REQUIRE((BuildNavalAirRankRule({ "test.rank", "rank-gain" }, plane, unchanged) == 0 && unchanged.classMask == naval_air_rank::kClassPlane));
    REQUIRE((BuildNavalAirRankRule({ "test.rank", "rank-gain" }, both, unchanged) == 0 && unchanged.classMask == naval_air_rank::kClassAll));
    const naval_air_rank::Rule mapped = unchanged;
    UNSCOPED_INFO("rank builder rejects duplicate and unknown class tokens and leaves the output unchanged");
    REQUIRE(BuildNavalAirRankRule({ "test.rank", "rank-gain" }, repeated, unchanged) == naval_air_rank::kInvalidArgument);
    REQUIRE(BuildNavalAirRankRule({ "test.rank", "rank-gain" }, unknown, unchanged) == naval_air_rank::kInvalidArgument);
    REQUIRE(std::memcmp(&unchanged, &mapped, sizeof(mapped)) == 0);

    const auto existing = fixtures();
    UNSCOPED_INFO("existing kinds before naval and air rank");
    REQUIRE(PublishRulesBundle(existing).published);
    auto mixed = renamed(existing, "rank.bundle");
    UNSCOPED_INFO("a second provider's copies of the existing kinds");
    REQUIRE(PublishRulesBundle(mixed).published);
    const auto before = snapshot();
    mixed.rules.push_back({ 77, built });
    bool succeeded = false;
    for (int64_t step = 0; step < 200; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(mixed);
        }();
        if (result.published)
        {
            succeeded = true;
            break;
        }
        UNSCOPED_INFO("rank preparation failure rolled back every kind");
        REQUIRE((snapshot() == before && !naval_air_rank::IsEnabled()));
    }
    UNSCOPED_INFO("mixed rank bundle eventually publishes");
    REQUIRE((succeeded && naval_air_rank::IsEnabled() && naval_air_rank::RuleCount() == 1));
    const auto accepted = snapshot();
    auto       replay   = mixed;
    dirtyTails(replay.rules.back());
    std::reverse(replay.rules.begin(), replay.rules.end());
    UNSCOPED_INFO("normalized reversed rank replay preserves all kinds");
    REQUIRE((PublishRulesBundle(replay).published && snapshot() == accepted));

    auto second = built;
    std::strcpy(second.ruleId, "rank-gain-2");
    UNSCOPED_INFO("a second rank rule identity coexists");
    REQUIRE((PublishRulesBundle({ { { 1, second } } }).published && naval_air_rank::RuleCount() == 2 && naval_air_rank::IsEnabled()));

    // A replacement transaction removes only its own previous records.
    RulesBundle   previous{ { { 1, built }, { 2, second } } };
    RulesBundle   none;
    PublishResult result;
    auto          prepared = PrepareRulesBundle(none, previous, result);
    UNSCOPED_INFO("clearing the owned rank records");
    REQUIRE(prepared);
    prepared->Commit();
    UNSCOPED_INFO("both rank records cleared and the other kinds kept");
    REQUIRE((!naval_air_rank::IsEnabled() && naval_air_rank::RuleCount() == 0 && snapshot() == before));

    // A retained native record of the same identity is a conflict for a replacement.
    RulesBundle native{ { { 1, built } } };
    REQUIRE(PublishRulesBundle(native).published);
    const auto owned = snapshot();
    UNSCOPED_INFO("replacement refuses an identity it does not own");
    REQUIRE_FALSE(PrepareRulesBundle(native, none, result));
    REQUIRE((result.domain == Domain::NavalAirRankRule && result.nativeResult == naval_air_rank::kConflict && result.bundleIndex == 1));
    UNSCOPED_INFO("rejected replacement left the retained rule published");
    REQUIRE((snapshot() == owned && naval_air_rank::IsEnabled()));
}

UpgradeFields upgradeFields()
{
    return { "ship", "infiltration", "attack_percent", "city", "Bombardment", "Siege", "+50% attack against cities", 2, 50 };
}

void TestNavalAirUpgrade()
{
    reset();
    naval_air_upgrade::Rule built;
    std::memset(&built, 0xFF, sizeof(built));
    const char* reason = nullptr;
    UNSCOPED_INFO("upgrade builder maps every field");
    REQUIRE((BuildNavalAirUpgradeRule({ "test.upgrade", "bombardment" }, upgradeFields(), built, &reason) == 0 && built.structSize == sizeof(built)));
    REQUIRE((built.unitClass == naval_air_upgrade::kClassShip && built.slot == 2 && built.icon == 1 && built.effect == naval_air_upgrade::kEffectAttackPercent));
    REQUIRE((built.amount == 50 && built.against == naval_air_upgrade::kAgainstCity && std::strcmp(built.name, "Bombardment") == 0));
    REQUIRE((std::strcmp(built.moniker, "Siege") == 0 && std::strcmp(built.description, "+50% attack against cities") == 0));
    UNSCOPED_INFO("a native icon carries no package key");
    REQUIRE((built.icon == 1 && built.iconKey[0] == '\0'));

    naval_air_upgrade::Rule unchanged = built;
    const auto              rejected  = [&](UpgradeFields fields, std::string_view expected, RuleIdentity ids = { "test.upgrade", "bombardment" })
    {
        reason = nullptr;
        UNSCOPED_INFO("upgrade builder rejection: " << expected);
        REQUIRE((BuildNavalAirUpgradeRule(ids, fields, unchanged, &reason) == naval_air_upgrade::kInvalidArgument && reason && expected == reason && std::memcmp(&unchanged, &built, sizeof(built)) == 0));
    };
    rejected(upgradeFields(), "id: invalid", { "test.upgrade", "" });
    const std::string longText(200, 'a');
    auto              fields = upgradeFields();
    fields.unitClass         = "boat";
    rejected(fields, "class: invalid token");
    for (const char* icon : { "Infiltration", "", "ship-armor", "ship armor", "123456789012345678901234" })
    {
        fields      = upgradeFields();
        fields.icon = icon;
        rejected(fields, "icon: invalid token");
    }
    fields        = upgradeFields();
    fields.effect = "attack";
    rejected(fields, "effect: invalid token");
    fields         = upgradeFields();
    fields.against = "sea";
    rejected(fields, "against: invalid token");
    fields         = upgradeFields();
    fields.against = "";
    rejected(fields, "against: required for a percent effect");
    fields        = upgradeFields();
    fields.effect = "defense_percent";
    rejected(fields, "against: defense_percent cannot target a city");
    fields        = upgradeFields();
    fields.effect = "movement";
    rejected(fields, "against: not allowed for this effect");
    fields        = upgradeFields();
    fields.effect = "naval_support_percent";
    rejected(fields, "against: not allowed for this effect");
    fields        = upgradeFields();
    fields.effect = "capture_percent";
    rejected(fields, "against: not allowed for this effect");
    fields.against = "";
    fields.amount  = 0;
    rejected(fields, "amount: expected 1..100 for capture_percent");
    fields.amount = 101;
    rejected(fields, "amount: expected 1..100 for capture_percent");
    fields.amount    = 50;
    fields.unitClass = "plane";
    rejected(fields, "class: capture_percent requires ship");
    fields.unitClass = "ship";
    naval_air_upgrade::Rule capture{};
    UNSCOPED_INFO("capture builds for a ship without a target");
    REQUIRE((BuildNavalAirUpgradeRule({ "test.upgrade", "prize" }, fields, capture) == 0 && capture.effect == naval_air_upgrade::kEffectCapturePercent && capture.against == naval_air_upgrade::kAgainstNone && capture.amount == 50));
    fields      = upgradeFields();
    fields.slot = 6;
    rejected(fields, "slot: expected 0..5");
    fields        = upgradeFields();
    fields.amount = 1001;
    rejected(fields, "amount: expected -1000..1000");
    fields      = upgradeFields();
    fields.name = "";
    rejected(fields, naval_air_upgrade::kNameReason);
    const std::string name25(25, 'n');
    fields.name = name25;
    rejected(fields, naval_air_upgrade::kNameReason);
    fields         = upgradeFields();
    fields.moniker = "Siege\xC3";
    rejected(fields, naval_air_upgrade::kMonikerReason);
    fields             = upgradeFields();
    fields.description = longText;
    rejected(fields, naval_air_upgrade::kDescriptionReason);

    fields         = upgradeFields();
    fields.effect  = "movement";
    fields.against = "";
    naval_air_upgrade::Rule movement{};
    UNSCOPED_INFO("movement builds without a target");
    REQUIRE((BuildNavalAirUpgradeRule({ "test.upgrade", "march-ship" }, fields, movement) == 0 && movement.against == naval_air_upgrade::kAgainstNone));

    // A key that is not a native token selects the package position and carries the key; a native token never does.
    fields      = upgradeFields();
    fields.icon = "nau_ship_armor";
    naval_air_upgrade::Rule packaged{};
    UNSCOPED_INFO("a package key builds a package icon");
    REQUIRE((BuildNavalAirUpgradeRule({ "test.upgrade", "bombardment" }, fields, packaged) == 0 && packaged.icon == naval_air_upgrade::kIconPackage && std::strcmp(packaged.iconKey, "nau_ship_armor") == 0));
    fields.icon = "12345678901234567890123";
    UNSCOPED_INFO("the longest package key builds");
    REQUIRE((BuildNavalAirUpgradeRule({ "test.upgrade", "bombardment" }, fields, packaged) == 0 && packaged.icon == naval_air_upgrade::kIconPackage && std::strlen(packaged.iconKey) == 23));
    fields.icon = "scout";
    UNSCOPED_INFO("a native token stays a native icon");
    REQUIRE((BuildNavalAirUpgradeRule({ "test.upgrade", "bombardment" }, fields, packaged) == 0 && packaged.icon == 8 && packaged.iconKey[0] == '\0'));

    UNSCOPED_INFO("the contract tokens are published per kind");
    REQUIRE((IsContractToken("naval_air_upgrade", "class", "plane") && !IsContractToken("naval_air_upgrade", "class", "air") && IsContractToken("naval_air_upgrade", "icon", "scout")));
    REQUIRE((IsContractToken("naval_air_upgrade", "icon", "nau_ship_armor") && !IsContractToken("naval_air_upgrade", "icon", "Scout") && !IsContractToken("naval_air_upgrade", "icon", "") && !IsContractToken("naval_air_upgrade", "icon", "123456789012345678901234")));
    REQUIRE((IsContractToken("naval_air_upgrade", "effect", "naval_support_percent") && IsContractToken("naval_air_upgrade", "effect", "capture_percent") && !IsContractToken("naval_air_upgrade", "effect", "creation_loyalty") && IsContractToken("naval_air_upgrade", "against", "any")));
    REQUIRE((!IsContractToken("naval_air_upgrade", "slot", "1") && !IsContractToken("unit_effect", "effect", "movement")));
    REQUIRE(SupportedRuleParameterValues("naval_air_upgrade", "class") == "ship, plane");
    REQUIRE(SupportedRuleParameterValues("naval_air_upgrade", "against") == "city, ship, air, land, any");

    const auto existing = fixtures();
    UNSCOPED_INFO("existing kinds before naval and air upgrade");
    REQUIRE(PublishRulesBundle(existing).published);
    auto mixed = renamed(existing, "upgrade.bundle");
    UNSCOPED_INFO("a second provider's copies of the existing kinds");
    REQUIRE(PublishRulesBundle(mixed).published);
    const auto before = snapshot();
    mixed.rules.push_back({ 77, built });
    bool succeeded = false;
    for (int64_t step = 0; step < 240; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(mixed);
        }();
        if (result.published)
        {
            succeeded = true;
            break;
        }
        UNSCOPED_INFO("upgrade preparation failure rolled back every kind");
        REQUIRE((snapshot() == before && !naval_air_upgrade::IsEnabled() && naval_air_upgrade::Current() == nullptr));
    }
    UNSCOPED_INFO("mixed upgrade bundle eventually publishes");
    REQUIRE((succeeded && naval_air_upgrade::IsEnabled() && naval_air_upgrade::RuleCount() == 1 && naval_air_upgrade::Current() != nullptr));
    const auto accepted = snapshot();
    auto       replay   = mixed;
    std::reverse(replay.rules.begin(), replay.rules.end());
    UNSCOPED_INFO("reversed upgrade replay preserves all kinds");
    REQUIRE((PublishRulesBundle(replay).published && snapshot() == accepted));

    auto sameSlot = built;
    std::strcpy(sameSlot.ruleId, "other-id");
    UNSCOPED_INFO("a second identity for the same class and slot conflicts and changes nothing");
    const auto conflict = PublishRulesBundle({ { { 1, sameSlot } } });
    REQUIRE((!conflict.published && conflict.domain == Domain::NavalAirUpgradeRule && conflict.nativeResult == naval_air_upgrade::kConflict && snapshot() == accepted));
    auto otherSlot = built;
    std::strcpy(otherSlot.ruleId, "other-slot");
    otherSlot.slot = 3;
    UNSCOPED_INFO("another slot coexists");
    REQUIRE((PublishRulesBundle({ { { 1, otherSlot } } }).published && naval_air_upgrade::RuleCount() == 2));

    // A replacement transaction removes only its own previous records.
    RulesBundle   previous{ { { 1, built }, { 2, otherSlot } } };
    RulesBundle   none;
    PublishResult result;
    auto          prepared = PrepareRulesBundle(none, previous, result);
    UNSCOPED_INFO("clearing the owned upgrade records");
    REQUIRE(prepared);
    prepared->Commit();
    UNSCOPED_INFO("both upgrade records cleared and the other kinds kept");
    REQUIRE((!naval_air_upgrade::IsEnabled() && naval_air_upgrade::RuleCount() == 0 && naval_air_upgrade::Current() == nullptr && snapshot() == before));

    // A retained native record of the same identity is a conflict for a replacement.
    RulesBundle native{ { { 1, built } } };
    REQUIRE(PublishRulesBundle(native).published);
    const auto owned = snapshot();
    UNSCOPED_INFO("replacement refuses an identity it does not own");
    REQUIRE_FALSE(PrepareRulesBundle(native, none, result));
    REQUIRE((result.domain == Domain::NavalAirUpgradeRule && result.nativeResult == naval_air_upgrade::kConflict && result.bundleIndex == 1));
    UNSCOPED_INFO("rejected replacement left the retained rule published");
    REQUIRE((snapshot() == owned && naval_air_upgrade::IsEnabled()));
}

void TestBuildingVeteran()
{
    reset();
    building_veteran::Rule built;
    std::memset(&built, 0xFF, sizeof(built));
    UNSCOPED_INFO("veteran builder maps the Harbor and class tokens");
    REQUIRE((BuildBuildingVeteranRule({ "test.veteran", "harbor-veteran" }, "harbor", "ship", built) == 0 && built.structSize == sizeof(built)));
    REQUIRE((built.buildingMask == 0x2000 && built.classMask == building_veteran::kClassShip));
    for (const int32_t reserved : built.reserved)
    {
        UNSCOPED_INFO("veteran builder clears reserved fields");
        REQUIRE(reserved == 0);
    }
    building_veteran::Rule plane{};
    UNSCOPED_INFO("veteran builder maps the plane class");
    REQUIRE((BuildBuildingVeteranRule({ "test.veteran", "harbor-plane" }, "harbor", "plane", plane) == 0 && plane.classMask == building_veteran::kClassPlane));

    building_veteran::Rule unchanged = built;
    const auto             rejects   = [&](std::string_view building, std::string_view unitClass, const char* provider = "test.veteran", const char* id = "harbor-veteran")
    {
        return BuildBuildingVeteranRule({ provider, id }, building, unitClass, unchanged) == building_veteran::kInvalidArgument && std::memcmp(&unchanged, &built, sizeof(built)) == 0;
    };
    UNSCOPED_INFO("veteran builder rejects every other building, class and identity and leaves the output unchanged");
    REQUIRE((rejects("library", "ship") && rejects("barracks", "ship") && rejects("Harbor", "ship") && rejects("", "ship")));
    REQUIRE((rejects("harbor", "land") && rejects("harbor", "Ship") && rejects("harbor", "")));
    REQUIRE((rejects("harbor", "ship", "test.veteran", "") && rejects("harbor", "ship", "Test.veteran")));

    UNSCOPED_INFO("the contract tokens are published for building and class only");
    REQUIRE((IsContractToken("building_veteran", "building", "harbor") && !IsContractToken("building_veteran", "building", "library") && !IsContractToken("building_veteran", "building", "ship")));
    REQUIRE((IsContractToken("building_veteran", "class", "ship") && IsContractToken("building_veteran", "class", "plane") && !IsContractToken("building_veteran", "class", "harbor")));
    REQUIRE(!IsContractToken("building_veteran", "units", "harbor"));
    REQUIRE((SupportedRuleParameterValues("building_veteran", "building") == "harbor" && SupportedRuleParameterValues("building_veteran", "class") == "ship, plane"));
    REQUIRE(SupportedRuleParameterValues("building_veteran", "units").empty());
    UNSCOPED_INFO("the building_yield library token is unchanged");
    REQUIRE((IsContractToken("building_yield", "building", "library") && !IsContractToken("building_yield", "building", "harbor")));

    const auto existing = fixtures();
    UNSCOPED_INFO("existing kinds before building veteran");
    REQUIRE(PublishRulesBundle(existing).published);
    auto mixed = renamed(existing, "veteran.bundle");
    UNSCOPED_INFO("a second provider's copies of the existing kinds");
    REQUIRE(PublishRulesBundle(mixed).published);
    const auto before = snapshot();
    mixed.rules.push_back({ 77, built });
    bool succeeded = false;
    for (int64_t step = 0; step < 200; ++step)
    {
        const auto result = [&]
        {
            const tests::ScopedPreparationFailure failAt(step);
            return PublishRulesBundle(mixed);
        }();
        if (result.published)
        {
            succeeded = true;
            break;
        }
        UNSCOPED_INFO("veteran preparation failure rolled back every kind");
        REQUIRE((snapshot() == before && !building_veteran::IsEnabled()));
    }
    UNSCOPED_INFO("mixed veteran bundle eventually publishes");
    REQUIRE((succeeded && building_veteran::EffectiveMasks().ship == 0x2000 && building_veteran::RuleCount() == 1));
    const auto accepted = snapshot();
    auto       replay   = mixed;
    dirtyTails(replay.rules.back());
    std::reverse(replay.rules.begin(), replay.rules.end());
    UNSCOPED_INFO("normalized reversed veteran replay preserves all kinds");
    REQUIRE((PublishRulesBundle(replay).published && snapshot() == accepted));

    UNSCOPED_INFO("a plane rule identity coexists and fills the plane mask");
    REQUIRE((PublishRulesBundle({ { { 1, plane } } }).published && building_veteran::RuleCount() == 2));
    const auto masks = building_veteran::EffectiveMasks();
    REQUIRE((masks.ship == 0x2000 && masks.plane == 0x2000));

    // A replacement transaction removes only its own previous records.
    RulesBundle   previous{ { { 1, built }, { 2, plane } } };
    RulesBundle   none;
    PublishResult result;
    auto          prepared = PrepareRulesBundle(none, previous, result);
    UNSCOPED_INFO("clearing the owned veteran records");
    REQUIRE(prepared);
    prepared->Commit();
    UNSCOPED_INFO("both veteran records cleared and the other kinds kept");
    REQUIRE((!building_veteran::IsEnabled() && building_veteran::RuleCount() == 0 && snapshot() == before));

    // A retained native record of the same identity is a conflict for a replacement.
    RulesBundle native{ { { 1, built } } };
    REQUIRE(PublishRulesBundle(native).published);
    const auto owned = snapshot();
    UNSCOPED_INFO("replacement refuses an identity it does not own");
    REQUIRE_FALSE(PrepareRulesBundle(native, none, result));
    REQUIRE((result.domain == Domain::BuildingVeteranRule && result.nativeResult == building_veteran::kConflict && result.bundleIndex == 1));
    UNSCOPED_INFO("rejected replacement left the retained rule published");
    REQUIRE((snapshot() == owned && building_veteran::IsEnabled()));

    auto changed      = built;
    changed.classMask = building_veteran::kClassPlane;
    UNSCOPED_INFO("a changed class under the same identity conflicts");
    const auto conflict = PublishRulesBundle({ { { 5, changed } } });
    REQUIRE((!conflict.published && conflict.domain == Domain::BuildingVeteranRule && conflict.nativeResult == building_veteran::kConflict && conflict.bundleIndex == 5 && snapshot() == owned));
}

} // namespace

void TestEraUnitAbility()
{
    const RuleIdentity    ids{ "provider", "rule" };
    EraAbilityReplacement built{};
    for (const char* civilization : { "aztec", "roman", "greek", "mongolian", "chinese" })
    {
        UNSCOPED_INFO(civilization);
        REQUIRE(BuildEraUnitAbility(ids, civilization, "ancient", "archers_plus_one_attack", built) == 0);
        REQUIRE((built.replacementAbility == ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK && built.unlockEra == UNLOCK_ERA_ANCIENT));
    }
    UNSCOPED_INFO("China's Ancient cell maps to the synthetic ability");
    REQUIRE((BuildEraUnitAbility(ids, "chinese", "ancient", "archers_plus_one_attack", built) == 0 &&
             built.civilization == CIVILIZATION_CHINESE && built.replacementAbility == 0x10001));
    const auto original = built;
    for (const auto& [civilization, era, ability] : std::vector<std::array<std::string_view, 3>>{
             { "china", "ancient", "archers_plus_one_attack" },
             { "chinese", "medieval", "archers_plus_one_attack" },
             { "chinese", "ancient", "knowledge_of_horseback_riding" },
             { "chinese", "ancient", "horseback_riding" },
             { "chinese", "ancient", "" } })
    {
        UNSCOPED_INFO(civilization << " " << era << " " << ability);
        REQUIRE(BuildEraUnitAbility(ids, civilization, era, ability, built) == ERA_ABILITIES_ERR_INVALID_ARGUMENT);
        REQUIRE(std::memcmp(&built, &original, sizeof(built)) == 0);
    }
    UNSCOPED_INFO("the Horseback kind rejects the unit ability");
    REQUIRE(BuildEraTechnologyAbility(ids, "chinese", "ancient", "archers_plus_one_attack", built) == ERA_ABILITIES_ERR_INVALID_ARGUMENT);
    UNSCOPED_INFO("the kind accepts only its own ability token, while text accepts both");
    REQUIRE(IsContractToken("era_unit_ability", "ability", "archers_plus_one_attack"));
    REQUIRE_FALSE(IsContractToken("era_unit_ability", "ability", "knowledge_of_horseback_riding"));
    REQUIRE(IsContractToken("nation_select_text", "ability", "archers_plus_one_attack"));
    REQUIRE(IsContractToken("nation_select_text", "ability", "knowledge_of_horseback_riding"));
    REQUIRE(SupportedRuleParameterValues("era_unit_ability", "ability") == "archers_plus_one_attack");
    REQUIRE(SupportedRuleParameterValues("era_unit_ability", "civilization") == SupportedRuleParameterValues("era_technology_ability", "civilization"));
    REQUIRE(SupportedRuleParameterValues("era_unit_ability", "civilization").find("chinese") != std::string::npos);
    NationSelectTextRule text{};
    REQUIRE(BuildNationSelectTextRule(ids, { "era_ability", "chinese", "ancient", "archers_plus_one_attack", {}, {}, {} }, "Archers +1 Attack", text) == 0);
    REQUIRE((text.civilization == CIVILIZATION_CHINESE && text.unlockEra == UNLOCK_ERA_ANCIENT && text.ability == ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK));
    UNSCOPED_INFO("a published replacement and its text compose");
    RulesBundle bundle;
    bundle.rules.push_back({ 1, original });
    bundle.rules.push_back({ 2, text });
    REQUIRE(PublishRulesBundle(bundle).published);
    REQUIRE(PublishRulesBundle(bundle).published);
    EraAbilityCellEvaluation cell{};
    REQUIRE(unique_era_abilities::TryEvaluate(CIVILIZATION_CHINESE, UNLOCK_ERA_ANCIENT, ERA_ABILITY_NEW_CITIES_PLUS_ONE_POPULATION, cell));
    REQUIRE((cell.effectiveAbility == ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK && cell.replacementCount == 1));
}

TEST_CASE("rules_bundle_parity", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestParity();
}

TEST_CASE("rules_bundle_builders", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestBuilders();
}

TEST_CASE("rules_bundle_era_unit_ability", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestEraUnitAbility();
}

TEST_CASE("rules_bundle_rollback", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestRollback();
}

TEST_CASE("rules_bundle_replay", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestReplay();
}

TEST_CASE("rules_bundle_allocation", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestAllocation();
}

TEST_CASE("rules_bundle_readers", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestReaders();
}

TEST_CASE("rules_bundle_buildingeffect", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestBuildingEffect();
}

TEST_CASE("rules_bundle_wondereffect", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestWonderEffect();
}

TEST_CASE("rules_bundle_city_founding_unit", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestCityFoundingUnit();
}

TEST_CASE("rules_bundle_naval_city_attack", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestNavalCityAttack();
}

TEST_CASE("rules_bundle_shore_ship_attack", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestShoreShipAttack();
}

TEST_CASE("rules_bundle_unit_stealth", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestUnitStealth();
}

TEST_CASE("rules_bundle_naval_air_rank", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestNavalAirRank();
}

TEST_CASE("rules_bundle_naval_air_upgrade", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestNavalAirUpgrade();
}

TEST_CASE("rules_bundle_building_veteran", "[ctest][rules-bundle]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestBuildingVeteran();
}

TEST_CASE("rules_bundle_replacement_rejects_late_native_collision", "[ctest][rules-bundle]")
{
    const tests::ScopedRegistryReset registryScope;
    const auto                       fixture = fixtures();
    const auto                       text    = std::find_if(fixture.rules.begin(), fixture.rules.end(), [](const auto& item)
                                                            {
                                       return std::holds_alternative<NationSelectTextRule>(item.request);
                                                            });
    REQUIRE(text != fixture.rules.end());
    const RulesBundle native{ { *text } };
    REQUIRE(PublishRulesBundle(native).published);
    const auto  nativeSnapshot = snapshot();
    RulesBundle old;
    old.rules.push_back(fixture.rules.front());
    PublishResult result;
    auto          prepared = PrepareRulesBundle(old, {}, result);
    REQUIRE(prepared);
    prepared->Commit();
    const auto accepted                                          = snapshot();
    auto       next                                              = old;
    std::get<TerrainYieldRule>(next.rules.front().request).value = 2;
    next.rules.push_back(*text);
    // Terrain prepared successfully before the text domain rejects native ownership.
    REQUIRE_FALSE(PrepareRulesBundle(next, old, result));
    REQUIRE(result.domain == Domain::NationSelectTextRule);
    REQUIRE(snapshot() == accepted);
    prepared = PrepareRulesBundle({}, old, result);
    REQUIRE(prepared);
    prepared->Commit();
    prepared->Commit();
    REQUIRE(snapshot() == nativeSnapshot);
}
