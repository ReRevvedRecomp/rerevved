#include "allocation_harness.hpp"
#include "building_effect_rules_registry.h"
#include "building_veteran_rules.h"
#include "host_settings.h"
#include "mod_script_rules.h"
#include "nation_select_text_registry.h"
#include "naval_air_rank_rules.h"
#include "naval_air_upgrade_rules.h"
#include "naval_city_attack_rules.h"
#include "preparation_failure.hpp"
#include "registry_scope.hpp"
#include "rules_bundle.h"
#include "rules_fixtures.hpp"
#include "shore_ship_attack_rules.h"
#include "terrain_yield_rules_registry.h"
#include "unique_era_abilities_registry.h"
#include "unique_unit_rules_registry.h"
#include "unit_combat_rules_registry.h"
#include "unit_effect_rules_registry.h"
#include "unit_movement_rules_registry.h"
#include "unit_production_cost_rules_registry.h"
#include "unit_stealth_rules.h"
#include "wonder_effect_rules_registry.h"
#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <limits>
#include <new>
#include <set>
#include <string>
#include <vector>

using namespace rerevved;
using namespace rerevved::rules_bundle;
using namespace rerevved::tests::rules_fixtures;
namespace allocation = rerevved::tests::allocation;

namespace
{

// Complete default package scripts, executed by the SDK Lua runtime.
const std::array<std::string_view, 8> scripts = {
    R"lua(local production_bonus = 1

return {
    provider_id = "aeshur.hills-production",
    rules = {
        {
            id = "hills-production", kind = "terrain_yield",
            terrain = "hill", component = "production",
            operation = "add", value = production_bonus,
        },
    },
}
)lua",
    R"lua(local forest_bonus = 50
local sign = forest_bonus >= 0 and "+" or ""

return {
    provider_id = "aeshur.jaguar-woodsman",
    rules = {
        {
            id = "jaguar-warrior-forest-attack", kind = "unit_combat",
            civilization = "aztec", base_unit_type = "warrior",
            identity = "jaguar_warrior", terrain = "forest",
            property = "attack", percentage_delta = forest_bonus,
        },
        {
            id = "jaguar-warrior-forest-defense", kind = "unit_combat",
            civilization = "aztec", base_unit_type = "warrior",
            identity = "jaguar_warrior", terrain = "forest",
            property = "defense", percentage_delta = forest_bonus,
        },
        {
            id = "jaguar-woodsman-text", kind = "nation_select_text",
            surface = "unique_unit", civilization = "aztec",
            base_unit_type = "warrior", identity = "jaguar_warrior",
            display_form = "unit",
            text = "Jaguar Warrior - Warrior with " .. sign .. forest_bonus
                .. "% Attack and Defense in Forest",
        },
    },
}
)lua",
    R"lua(local defense_bonus = 1
local sign = defense_bonus >= 0 and "+" or ""

return {
    provider_id = "aeshur.cataphracts-defense",
    rules = {
        {
            id = "cataphract-defense", kind = "unique_unit_scalar",
            civilization = "roman", base_unit_type = "knights",
            identity = "cataphract", property = "base_defense",
            operation = "add", value = defense_bonus,
        },
        {
            id = "cataphract-defense-text", kind = "nation_select_text",
            surface = "unique_unit", civilization = "roman",
            base_unit_type = "knights", identity = "cataphract",
            display_form = "unit",
            text = "Cataphract - Knight with " .. sign .. defense_bonus
                .. " base Defense",
        },
    },
}
)lua",
    R"lua(local movement_bonus = 1
local sign = movement_bonus >= 0 and "+" or ""

return {
    provider_id = "aeshur.keshik-movement",
    rules = {
        {
            id = "keshik-movement", kind = "unit_movement",
            civilization = "mongolian", base_unit_type = "horsemen",
            identity = "keshik", value = movement_bonus,
        },
        {
            id = "keshik-movement-text", kind = "nation_select_text",
            surface = "unique_unit", civilization = "mongolian",
            base_unit_type = "horsemen", identity = "keshik",
            display_form = "unit",
            text = "Keshik - Horseman with " .. sign .. movement_bonus
                .. " movement",
        },
    },
}
)lua",
    R"lua(local production_delta = -30

return {
    provider_id = "aeshur.hoplite-loyalty",
    rules = {
        {
            id = "hoplite-loyalty", kind = "unit_effect",
            civilization = "greek", base_unit_type = "phalanx",
            identity = "hoplite", effect = "creation_loyalty",
        },
        {
            id = "hoplite-production-cost", kind = "unit_production_cost",
            civilization = "greek", base_unit_type = "phalanx",
            identity = "hoplite", percentage_delta = production_delta,
        },
        {
            id = "hoplite-loyalty-text", kind = "nation_select_text",
            surface = "unique_unit", civilization = "greek",
            base_unit_type = "phalanx", identity = "hoplite",
            display_form = "unit",
            text = "Hoplite - Starts with Loyalty; costs 10 Production",
        },
    },
}
)lua",
    R"lua(return {
    provider_id = "aeshur.mongol-horseback",
    rules = {
        {
            id = "mongol-ancient-horseback-riding",
            kind = "era_technology_ability", civilization = "mongolian",
            unlock_era = "ancient",
            technology = "horseback_riding",
        },
        {
            id = "mongol-ancient-horseback-riding-text",
            kind = "nation_select_text", surface = "era_ability",
            civilization = "mongolian", unlock_era = "ancient",
            ability = "knowledge_of_horseback_riding",
            text = "Knowledge of Horseback Riding",
        },
    },
}
)lua",
    R"lua(return {
    provider_id = "aeshur.stonehenge-religion",
    rules = {
        {
            id = "stonehenge-religion", kind = "wonder_completion_technology",
            wonder = "stonehenge", technology = "religion",
        },
    },
}
)lua",
    R"lua(local gold_addition = 1

return {
    provider_id = "aeshur.chinese-library-gold",
    rules = {
        {
            id = "chinese-library-fixed-gold", kind = "building_yield",
            civilization = "china", building = "library", yield = "gold", amount = gold_addition,
        },
    },
}
)lua",
};

using rex::system::ModScriptPublishResult;
using rex::system::ModScriptStage;
using rex::system::ModScriptValue;

const std::array<std::vector<std::string>, 8> domains = { {
    { "terrain_yield" },
    { "unit_combat", "nation_select_text" },
    { "unique_unit_scalar", "nation_select_text" },
    { "unit_movement", "nation_select_text" },
    { "unit_effect", "unit_production_cost", "nation_select_text" },
    { "era_technology_ability", "nation_select_text" },
    { "wonder_completion_technology" },
    { "building_yield" },
} };

auto host = CreateModScriptRulesHost();

ModScriptValue decode(std::string_view source)
{
    auto result = rex::system::RunModScript("main.lua", source);
    UNSCOPED_INFO("SDK script execution: " << rex::system::ToString(result.error.stage) << ": " << result.error.message);
    REQUIRE(result.ok);
    return std::move(result.value);
}

ModScriptPublishResult publish(const ModScriptValue& value, size_t package = 0)
{
    return host->Publish({ "package", "main.lua", "rerevved.rules", 1, domains[package], value });
}

ModScriptPublishResult run(size_t package, std::string_view source)
{
    return publish(decode(source), package);
}

std::string mutate(size_t package, std::string_view edit)
{
    return "local function declarations()\n" + std::string(scripts[package]) +
           "\nend\nlocal bundle = declarations()\n" + std::string(edit) + "\nreturn bundle";
}

void rejected(size_t package, std::string_view edit, ModScriptStage stage = ModScriptStage::kSchema, std::string_view diagnostic = {})
{
    const auto before = snapshot();
    const auto result = run(package, mutate(package, edit));
    if (result.published || result.stage != stage || result.message.find(diagnostic) == std::string::npos)
    {
        UNSCOPED_INFO("wrong rejection or diagnostic; edit: " << edit << "; result: " << rex::system::ToString(result.stage) << ": " << result.message);
        REQUIRE(false);
    }
    UNSCOPED_INFO("rejected script changed a registry");
    REQUIRE(snapshot() == before);
}

RulesBundle packageFixture(size_t package)
{
    const std::array<size_t, 7> offsets{ 0, 1, 4, 6, 8, 11, 13 };
    const auto                  all = fixtures();
    RulesBundle                 result;
    for (size_t i = offsets[package]; i < offsets[package + 1]; ++i)
    {
        result.rules.push_back({ result.rules.size() + 1, all.rules[i].request });
    }
    return result;
}

void parity(size_t package, const RulesBundle& expectedBundle, std::string_view source)
{
    reset();
    UNSCOPED_INFO("native expected publication");
    REQUIRE(PublishRulesBundle(expectedBundle).published);
    const auto native = snapshot();
    reset();
    const auto result = run(package, source);
    UNSCOPED_INFO("Lua publication: " << result.message);
    REQUIRE(result.published);
    UNSCOPED_INFO("complete normalized native declaration/readback parity");
    REQUIRE(snapshot() == native);
}

void evaluateHills(int32_t bonus)
{
    for (int32_t native : { -3, 0, 1, 9, 100 })
    {
        TerrainYieldQuery query{};
        query.structSize  = sizeof(query);
        query.terrain     = TERRAIN_HILL;
        query.component   = TERRAIN_YIELD_PRODUCTION;
        query.nativeValue = native;
        TerrainYieldEvaluation result{};
        UNSCOPED_INFO("Hills evaluation");
        REQUIRE(EvaluateTerrainYield(&query, &result, sizeof(result)) == 0);
        UNSCOPED_INFO("Hills native + bonus parity");
        REQUIRE((result.nativeValue == native && result.finalValue == native + bonus &&
                 result.additiveCount == 1 && result.replacementCount == 0 && result.statusFlags == 0));
    }
}

void TestScripts()
{
    const auto contracts = host->contracts();
    UNSCOPED_INFO("contract descriptor");
    REQUIRE((contracts.size() == 1 && contracts[0].api == "rerevved.rules" && contracts[0].version == 1));
    const std::vector<std::string> implemented{
        "terrain_yield", "unit_combat", "unique_unit_scalar", "unit_movement", "unit_effect", "unit_production_cost", "era_technology_ability", "nation_select_text", "building_yield", "wonder_completion_technology", "city_founding_unit", "naval_city_attack", "shore_ship_attack", "unit_stealth", "naval_air_rank", "naval_air_upgrade", "unit_body", "crossbow_archer_unit", "era_unit_ability", "building_veteran", "civilization_starting_building", "civilization_terrain_yield", "civilization_building_cost", "civilization_unit_scalar", "civilization_technology"
    };
    UNSCOPED_INFO("all bound kinds");
    REQUIRE(contracts[0].domains == implemented);
    for (size_t package = 0; package < 6; ++package)
    {
        parity(package, packageFixture(package), scripts[package]);
        if (package == 0)
            evaluateHills(1);
        const auto before = snapshot();
        UNSCOPED_INFO("identical replay idempotence");
        REQUIRE((run(package, scripts[package]).published && snapshot() == before));
    }
    reset();
    for (size_t package = 0; package < 6; ++package)
    {
        UNSCOPED_INFO("combined script publication");
        REQUIRE(run(package, scripts[package]).published);
    }
    const auto combined = snapshot();
    reset();
    UNSCOPED_INFO("thirteen native declarations");
    REQUIRE(PublishRulesBundle(fixtures()).published);
    UNSCOPED_INFO("all thirteen declarations coexist");
    REQUIRE(snapshot() == combined);
}

void TestEdits()
{
    struct Edit
    {
        size_t      package;
        const char* from;
        const char* to;
        int32_t     value;
        const char* text;
    };

    const Edit edits[] = {
        { 0, "production_bonus = 1", "production_bonus = 2", 2, "" },
        { 1, "forest_bonus = 50", "forest_bonus = 25", 25, "Jaguar Warrior - Warrior with +25% Attack and Defense in Forest" },
        { 2, "defense_bonus = 1", "defense_bonus = 2", 2, "Cataphract - Knight with +2 base Defense" },
        { 3, "movement_bonus = 1", "movement_bonus = 2", 2, "Keshik - Horseman with +2 movement" },
        { 4, "production_delta = -30", "production_delta = -20", -20, "Hoplite - Starts with Loyalty; costs 12 Production" },
    };
    for (const auto& edit : edits)
    {
        auto expectedBundle = packageFixture(edit.package);
        for (auto& entry : expectedBundle.rules)
        {
            std::visit([&](auto& rule)
                       {
                           using T = std::decay_t<decltype(rule)>;
                           if constexpr (std::is_same_v<T, TerrainYieldRule> || std::is_same_v<T, UniqueUnitScalarRule> || std::is_same_v<T, UnitMovementRule>)
                               rule.value = edit.value;
                           else if constexpr (std::is_same_v<T, UnitCombatRule> || std::is_same_v<T, UnitProductionCostRule>)
                               rule.percentageDelta = edit.value;
                           else if constexpr (std::is_same_v<T, NationSelectTextRule>)
                           {
                               std::memset(rule.text, 0, sizeof(rule.text));
                               std::memcpy(rule.text, edit.text, std::strlen(edit.text));
                           }
                       },
                       entry.request);
        }
        std::string source(scripts[edit.package]);
        source.replace(source.find(edit.from), std::strlen(edit.from), edit.to);
        if (edit.package == 4)
        {
            constexpr std::string_view oldText = "Hoplite - Starts with Loyalty; costs 10 Production";
            source.replace(source.find(oldText), oldText.size(), edit.text);
        }
        parity(edit.package, expectedBundle, source);
        if (edit.package == 0)
            evaluateHills(2);
    }
}

ModScriptValue& ownedField(ModScriptValue& table, std::string_view name)
{
    for (auto& entry : table.entries)
        if (entry.key.string == name)
            return entry.value;
    UNSCOPED_INFO("owned field missing");
    REQUIRE(false);
    return table;
}

void rejectedOwned(size_t package, const ModScriptValue& value)
{
    const auto before = snapshot();
    const auto result = publish(value, package);
    UNSCOPED_INFO("owned schema rejection: " << result.message);
    REQUIRE((!result.published && result.stage == ModScriptStage::kSchema));
    UNSCOPED_INFO("rejected owned value changed a registry");
    REQUIRE(snapshot() == before);
}

void TestSchema()
{
    reset();
    std::set<std::string> schemas;
    for (size_t package = 0; package < 8; ++package)
    {
        auto        root  = decode(scripts[package]);
        const auto& rules = ownedField(root, "rules");
        for (size_t i = 0; i < rules.entries.size(); ++i)
        {
            auto        record = rules.entries[i].value;
            std::string schema = ownedField(record, "kind").string;
            if (schema == "nation_select_text")
            {
                schema += ":" + ownedField(record, "surface").string;
            }
            if (!schemas.insert(schema).second)
            {
                continue;
            }
            CAPTURE(schema);
            auto  changed       = root;
            auto& entries       = ownedField(changed, "rules").entries[i].value.entries;
            auto  extra         = record.entries.front();
            extra.key.string    = "extra";
            extra.value         = {};
            extra.value.type    = ModScriptValue::Type::kBoolean;
            extra.value.boolean = true;
            entries.push_back(extra);
            rejectedOwned(package, changed);
            for (const auto& entry : record.entries)
            {
                CAPTURE(entry.key.string);
                auto  missing = root;
                auto& fields  = ownedField(missing, "rules").entries[i].value.entries;
                std::erase_if(fields, [&](const auto& field)
                              {
                                  return field.key.string == entry.key.string;
                              });
                rejectedOwned(package, missing);
                // The Lua numeric-string case below keeps its exact diagnostic.
                if (package == 0 && entry.key.string == "value")
                {
                    continue;
                }
                auto  wrong = root;
                auto& value = ownedField(ownedField(wrong, "rules").entries[i].value, entry.key.string);
                value       = {};
                if (entry.value.type == ModScriptValue::Type::kString)
                {
                    value.type    = ModScriptValue::Type::kInteger;
                    value.integer = 1;
                }
                else
                {
                    value.type   = ModScriptValue::Type::kString;
                    value.string = "1";
                }
                rejectedOwned(package, wrong);
            }
        }
    }
    const char* rootCases[] = {
        "bundle = 1",
        "bundle.provider_id = nil",
        "bundle.rules = nil",
        "bundle.extra = true",
        "bundle[1] = true",
        "bundle.provider_id = 1",
        "bundle.rules = 1",
        "bundle.rules = {}",
        "local rule = bundle.rules[1]; for i = 2,257 do bundle.rules[i] = rule end",
        "bundle.rules[3] = bundle.rules[1]",
        "bundle.rules.extra = bundle.rules[1]",
        "bundle.rules[0] = bundle.rules[1]",
        "bundle.rules[1] = false",
        "bundle.rules[1][1] = true",
        "bundle['bad\\0key'] = 1",
        "bundle.rules[1]['bad\\0key'] = 1",
    };
    for (const auto edit : rootCases)
        rejected(0, edit);
    rejected(0, "bundle.rules[1].kind = 'unknown'", ModScriptStage::kSupport, "field kind: unsupported");
    const auto                     hills = decode(scripts[0]);
    const std::vector<std::string> wrongDomains{ "unit_combat" };
    auto                           result = host->Publish({ "package", "main.lua", "rerevved.rules", 1, wrongDomains, hills });
    UNSCOPED_INFO("undeclared returned kind");
    REQUIRE((!result.published && result.stage == ModScriptStage::kSchema && result.message.find("not declared") != std::string::npos));
    for (auto request : {
             rex::system::ModScriptPublishRequest{ "package", "main.lua", "other", 1, domains[0], hills },
             rex::system::ModScriptPublishRequest{ "package", "main.lua", "rerevved.rules", 2, domains[0], hills } })
    {
        result = host->Publish(request);
        UNSCOPED_INFO("api/version mismatch");
        REQUIRE((!result.published && result.stage == ModScriptStage::kSupport));
    }
    for (const auto value : { "1.5", "2147483648", "-2147483649", "true", "{}" })
        rejected(0, "bundle.rules[1].value = " + std::string(value));
    rejected(0, "bundle.rules[1].value = '1'", ModScriptStage::kSchema, "rules[1] hills-production: field value: expected integer, got string");
    for (const auto value : { "2147483647", "-2147483648", "2.0", "-2.0" })
    {
        reset();
        UNSCOPED_INFO("int32 endpoints and integral floats accepted");
        REQUIRE(run(0, mutate(0, "bundle.rules[1].value = " + std::string(value))).published);
    }
    for (const auto fieldName : { "bundle.provider_id", "bundle.rules[1].id" })
    {
        for (const auto id : { "", "UPPER", "-start", ".start", "_start", "white space", "a/b", "a:b", "a\\0b", "a\\255" })
            rejected(0, std::string(fieldName) + " = '" + id + "'");
        rejected(0, std::string(fieldName) + " = '" + std::string(64, 'a') + "'");
        reset();
        UNSCOPED_INFO("63-byte ID with permitted charset");
        REQUIRE(run(0, mutate(0, std::string(fieldName) + " = '0._-" + std::string(59, 'a') + "'")).published);
    }
    for (const auto text : { "", "a\\0b", "a\\nb", "a\\127", "a\\255" })
        rejected(1, "bundle.rules[3].text = '" + std::string(text) + "'");
    rejected(1, "bundle.rules[3].text = '" + std::string(256, 'a') + "'");
    for (size_t length : { 1u, 255u })
    {
        reset();
        UNSCOPED_INFO("text length boundaries");
        REQUIRE(run(1, mutate(1, "bundle.rules[3].text = '" + std::string(length, '~') + "'")).published);
    }
    rejected(1, "bundle.rules[3].unlock_era = 'ancient'");
    rejected(1, "bundle.rules[3].ability = 'knowledge_of_horseback_riding'");
    rejected(1, "bundle.rules[3].display_form = nil");
    rejected(1, "bundle.rules[3].display_form = 'army'");
    rejected(1, "bundle.rules[3].surface = 'leader'");
    for (const auto fieldName : { "base_unit_type", "identity", "display_form" })
        rejected(5, "bundle.rules[2]." + std::string(fieldName) + " = 'unused'");
    for (const auto fieldName : { "civilization", "unlock_era", "ability" })
        rejected(5, "bundle.rules[2]." + std::string(fieldName) + " = nil");
    const std::array<std::vector<std::string>, 6> tokens = { {
        { "terrain", "component", "operation" },
        { "civilization", "base_unit_type", "identity", "terrain", "property" },
        { "civilization", "base_unit_type", "identity", "property", "operation" },
        { "civilization", "base_unit_type", "identity" },
        { "civilization", "base_unit_type", "identity", "effect" },
        { "civilization", "unlock_era", "technology" },
    } };
    for (size_t package = 0; package < tokens.size(); ++package)
        for (const auto& name : tokens[package])
            rejected(package, "bundle.rules[1]." + name + " = 'unreviewed'");
    rejected(1, "bundle.rules[1].civilization = 'roman'");
    rejected(1, "bundle.rules[1].terrain = 'hill'");
    rejected(5, "bundle.rules[2].ability = 'unreviewed'");
    reset();
    UNSCOPED_INFO("256 dense records accepted and deduplicated");
    REQUIRE(run(0, mutate(0, "local rule = bundle.rules[1]; for i = 2,256 do bundle.rules[i] = rule end")).published);
}

void TestParameterizedKinds()
{
    reset();
    REQUIRE(run(0, scripts[0]).published);
    rejected(5, "bundle.rules[1].technology = 'writing'", ModScriptStage::kSchema, "field technology: unsupported value; supported values: horseback_riding");
    rejected(6, "bundle.rules[1].technology = 'horseback_riding'", ModScriptStage::kSchema, "field technology: unsupported value; supported values: religion");
    rejected(7, "bundle.rules[1].civilization = 'roman'", ModScriptStage::kSchema, "field civilization: unsupported value; supported values: china");
    rejected(5, "bundle.rules[1].kind = 'era_ability_replacement'", ModScriptStage::kSupport, "field kind: unsupported kind era_ability_replacement");
    rejected(6, "bundle.rules[1].kind = 'wonder_effect'", ModScriptStage::kSupport, "field kind: unsupported kind wonder_effect");
    rejected(7, "bundle.rules[1].kind = 'building_effect'", ModScriptStage::kSupport, "field kind: unsupported kind building_effect");
    rejected(5, "bundle.rules[1].replacement_ability = 'knowledge_of_horseback_riding'", ModScriptStage::kSchema, "field replacement_ability: unknown field");
    rejected(6, "bundle.rules[1].amount = 0", ModScriptStage::kSchema, "field amount: unknown field");
    rejected(7, "bundle.rules[1].effect = 'chinese_library_fixed_gold'", ModScriptStage::kSchema, "field effect: unknown field");
    rejected(7, "bundle.rules[1].amount = 1.5", ModScriptStage::kSchema, "field amount:");
}

void TestBuildingEffectPublication()
{
    reset();
    UNSCOPED_INFO("Building-only bundle publishes");
    REQUIRE(run(7, scripts[7]).published);
    int32_t amount = 0;
    UNSCOPED_INFO("Building rule retained with its amount");
    REQUIRE((building_effect_rules::RuleCount() == 1 && building_effect_rules::TryGetEffectiveAmount(amount) && amount == 1));
    const building_effect_rules::CacheQuery query{ 1000, 0x40001000u, building_effect_rules::kModeCacheOnly, 3, 3, CIVILIZATION_CHINESE, true, false, 10, 0, 0, 0 };
    const auto                              decision = building_effect_rules::EvaluateCachePhase(query);
    UNSCOPED_INFO("published Building rule is evaluated");
    REQUIRE((decision.applyCache && decision.newCache == 11));
    const auto published = snapshot();
    UNSCOPED_INFO("identical Building replay is idempotent");
    REQUIRE((run(7, scripts[7]).published && snapshot() == published));

    // A different amount for the same identity conflicts across bundles.
    const std::string conflict = "rules[1] chinese-library-fixed-gold: conflicting rule identity; native result -12; no rules from this bundle published";
    UNSCOPED_INFO("exact conflict diagnostic");
    REQUIRE(run(7, mutate(7, "bundle.rules[1].amount = 2")).message == conflict);
    rejected(7, "bundle.rules[1].amount = 2", ModScriptStage::kPublish, "conflicting rule identity");
    rejected(7, "bundle.rules[1].amount = 0", ModScriptStage::kPublish, "native result -12");

    // Distinct identities add; an out-of-range sum is rejected with nothing retained.
    UNSCOPED_INFO("distinct identity composes");
    REQUIRE((run(7, mutate(7, "bundle.rules[1].id = 'second-gold'; bundle.rules[1].amount = -3")).published &&
             building_effect_rules::TryGetEffectiveAmount(amount) && amount == -2 && building_effect_rules::RuleCount() == 2));
    const auto composed = snapshot();
    rejected(7, "bundle.rules[1].id = 'tiny-gold'; bundle.rules[1].amount = -2147483647", ModScriptStage::kPublish, "native result -10");
    UNSCOPED_INFO("sum overflow retained nothing");
    REQUIRE(snapshot() == composed);

    // Building records publish atomically with the bundle's other domains.
    const std::vector<std::string> mixedDomains{ "terrain_yield", "building_yield", "wonder_completion_technology" };
    const std::string              terrain = "bundle.rules[2] = { id='mixed-terrain', kind='terrain_yield', terrain='hill', component='production', operation='add', value=2 }";
    const auto                     mixed   = [&](const std::string& edit)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, mixedDomains, decode(mutate(7, edit)) });
    };
    auto result = mixed(terrain + "; bundle.rules[1].id = 'third-gold'; bundle.rules[1].amount = 5");
    UNSCOPED_INFO("Building and terrain records publish together");
    REQUIRE((result.published && building_effect_rules::TryGetEffectiveAmount(amount) && amount == 3));
    evaluateHills(2);
    const auto both = snapshot();

    std::string otherTerrain = terrain;
    otherTerrain.replace(otherTerrain.find("mixed-terrain"), 13, "other-terrain");
    result = mixed(otherTerrain + "; bundle.rules[1].amount = 2");
    UNSCOPED_INFO("later Building conflict fails the bundle");
    REQUIRE((!result.published && result.stage == ModScriptStage::kPublish && result.message.find("conflicting rule identity") != std::string::npos));
    UNSCOPED_INFO("a Building conflict published no terrain record");
    REQUIRE(snapshot() == both);

    const std::string wonder = "bundle.rules[2] = { id='mixed-wonder', kind='wonder_completion_technology', wonder='stonehenge', technology='writing' }";
    result                   = mixed(wonder + "; bundle.rules[1].id = 'fourth-gold'");
    UNSCOPED_INFO("an unsupported technology rejects the whole bundle");
    REQUIRE((!result.published && result.stage == ModScriptStage::kSchema &&
             result.message == "rules[2] mixed-wonder: field technology: unsupported value; supported values: religion"));
    UNSCOPED_INFO("an unsupported technology published no Building record");
    REQUIRE(snapshot() == both);

    // A failure anywhere leaves the registry as it was.
    for (int64_t checkpoint = 0; checkpoint < 200; ++checkpoint)
    {
        {
            const tests::ScopedPreparationFailure failAt(checkpoint);
            result = mixed(otherTerrain + "; bundle.rules[1].id = 'fifth-gold'; bundle.rules[1].amount = 1");
        }
        if (result.published)
        {
            UNSCOPED_INFO("preparation sweep eventually publishes");
            REQUIRE((building_effect_rules::TryGetEffectiveAmount(amount) && amount == 4));
            return;
        }
        UNSCOPED_INFO("preparation failure left a partial publication");
        REQUIRE((result.stage == ModScriptStage::kPublish && snapshot() == both));
    }
    UNSCOPED_INFO("Building preparation sweep never succeeded");
    REQUIRE(false);
}

std::vector<BuildingEffectRuleV2> observedBuilding;
std::vector<WonderEffectRuleV2>   observedWonder;

template <typename Rule>
Rule expectedEffect(const char* provider, const char* id, int32_t effect, int32_t amount)
{
    Rule rule{};
    rule.structSize = sizeof(rule);
    std::memcpy(rule.providerId, provider, std::strlen(provider));
    std::memcpy(rule.ruleId, id, std::strlen(id));
    rule.effect = effect;
    rule.amount = amount;
    return rule;
}

void TestEffectRequests()
{
    reset();
    observedBuilding.clear();
    observedWonder.clear();
    rerevved::ObserveEffectRequestsForTests([](const BuildingEffectRuleV2& rule)
                                            {
                                                observedBuilding.push_back(rule);
                                            },
                                            [](const WonderEffectRuleV2& rule)
                                            {
                                                observedWonder.push_back(rule);
                                            });
    run(6, scripts[6]);
    run(7, scripts[7]);
    run(7, mutate(7, "bundle.rules[1].amount = 0"));
    rerevved::ObserveEffectRequestsForTests(nullptr, nullptr);
    const auto                 wonder     = expectedEffect<WonderEffectRuleV2>("aeshur.stonehenge-religion", "stonehenge-religion", WONDER_EFFECT_STONEHENGE_RELIGION, 0);
    const BuildingEffectRuleV2 building[] = {
        expectedEffect<BuildingEffectRuleV2>("aeshur.chinese-library-gold", "chinese-library-fixed-gold", BUILDING_EFFECT_CHINESE_LIBRARY_FIXED_GOLD, 1),
        expectedEffect<BuildingEffectRuleV2>("aeshur.chinese-library-gold", "chinese-library-fixed-gold", BUILDING_EFFECT_CHINESE_LIBRARY_FIXED_GOLD, 0),
    };
    UNSCOPED_INFO("each effect request reaches its support check");
    REQUIRE((observedWonder.size() == 1 && observedBuilding.size() == 2));
    UNSCOPED_INFO("complete Stonehenge V2 request");
    REQUIRE(std::memcmp(&observedWonder[0], &wonder, sizeof(WonderEffectRuleV2)) == 0);
    for (size_t i = 0; i < 2; ++i)
    {
        UNSCOPED_INFO("complete Library V2 request");
        REQUIRE(std::memcmp(&observedBuilding[i], &building[i], sizeof(BuildingEffectRuleV2)) == 0);
    }
}

void TestWonderEffectPublication()
{
    reset();
    UNSCOPED_INFO("Religion grant bundle publishes");
    REQUIRE(run(6, scripts[6]).published);
    UNSCOPED_INFO("Religion grant retained");
    REQUIRE((wonder_effect_rules::RuleCount() == 1 && wonder_effect_rules::IsStonehengeReligionActive()));
    const auto published = snapshot();
    UNSCOPED_INFO("identical Religion replay is idempotent");
    REQUIRE((run(6, scripts[6]).published && snapshot() == published));

    // Wonder records publish atomically with the bundle's other domains.
    const std::vector<std::string> mixedDomains{ "terrain_yield", "building_yield", "wonder_completion_technology" };
    const auto                     mixed = [&](const std::string& edit)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, mixedDomains, decode(mutate(6, edit)) });
    };
    const std::string terrain = "bundle.rules[2] = { id='mixed-terrain', kind='terrain_yield', terrain='hill', component='production', operation='add', value=2 }";
    const std::string gold    = "bundle.rules[3] = { id='mixed-gold', kind='building_yield', civilization='china', building='library', yield='gold', amount=1 }";
    auto              result  = mixed("bundle.rules[1].id = 'second-religion'; " + terrain + "; " + gold);
    int32_t           amount  = 0;
    UNSCOPED_INFO("Religion, terrain and Building records publish together");
    REQUIRE((result.published && wonder_effect_rules::RuleCount() == 2 && building_effect_rules::TryGetEffectiveAmount(amount) && amount == 1));
    evaluateHills(2);
    const auto all = snapshot();

    std::string otherTerrain = terrain;
    otherTerrain.replace(otherTerrain.find("mixed-terrain"), 13, "other-terrain");
    std::string otherGold = gold;
    otherGold.replace(otherGold.find("mixed-gold"), 10, "other-gold");
    result = mixed("bundle.rules[1].technology = 'writing'; " + otherTerrain + "; " + otherGold);
    UNSCOPED_INFO("an unsupported technology rejects the whole bundle");
    REQUIRE((!result.published && result.stage == ModScriptStage::kSchema &&
             result.message == "rules[1] stonehenge-religion: field technology: unsupported value; supported values: religion"));
    UNSCOPED_INFO("an unsupported technology published no terrain or Building record");
    REQUIRE(snapshot() == all);

    // A failure anywhere leaves the registries as they were.
    for (int64_t checkpoint = 0; checkpoint < 200; ++checkpoint)
    {
        {
            const tests::ScopedPreparationFailure failAt(checkpoint);
            result = mixed("bundle.rules[1].id = 'fourth-religion'; " + otherTerrain);
        }
        if (result.published)
        {
            UNSCOPED_INFO("preparation sweep eventually publishes");
            REQUIRE(wonder_effect_rules::RuleCount() == 3);
            return;
        }
        UNSCOPED_INFO("preparation failure left a partial publication");
        REQUIRE((result.stage == ModScriptStage::kPublish && snapshot() == all));
    }
    UNSCOPED_INFO("Wonder preparation sweep never succeeded");
    REQUIRE(false);
}

void TestUnitBody()
{
    reset();
    const std::vector<std::string> declared{ "unit_body" };
    const auto                     publish = [&](const std::string& body)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode("return { provider_id='test.body', rules={ { id='body', kind='unit_body', identity='chu_ko_nu', body='" + body + "' } } }") });
    };
    UNSCOPED_INFO("no rule keeps the game's body");
    REQUIRE(unit_body_names::SelectBodyName(CIVILIZATION_CHINESE, UNIT_TYPE_CROSSBOW_ARCHER).empty());
    UNSCOPED_INFO("Lua names the Chu-Ko-Nu body");
    REQUIRE(publish("chu_ko_nu.xml").published);
    REQUIRE(unit_body_names::SelectBodyName(CIVILIZATION_CHINESE, UNIT_TYPE_CROSSBOW_ARCHER) == "chu_ko_nu.xml");
    UNSCOPED_INFO("replay is idempotent, and a changed body under the same rule ID fails");
    REQUIRE(publish("chu_ko_nu.xml").published);
    REQUIRE_FALSE(publish("other_body.xml").published);
    UNSCOPED_INFO("a name that is not a plain manifest file is refused and the published body stays");
    for (const std::string refused : { "chu_ko_nu", "..\\\\a.xml", "a/b.xml", "a b.xml" })
    {
        const auto result = publish(refused);
        REQUIRE_FALSE(result.published);
        REQUIRE(result.message.find("field body") != std::string::npos);
    }
    REQUIRE(unit_body_names::SelectBodyName(CIVILIZATION_CHINESE, UNIT_TYPE_CROSSBOW_ARCHER) == "chu_ko_nu.xml");
}

void TestCrossbowArcherUnit()
{
    reset();
    const std::vector<std::string> declared{ "crossbow_archer_unit" };
    const auto                     publish = [&](const std::string& fields, const std::string& id = "unit")
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode("return { provider_id='test.crossbow', rules={ { id='" + id + "', kind='crossbow_archer_unit', " + fields + " } } }") });
    };
    UNSCOPED_INFO("no rule leaves the unit unpublished");
    REQUIRE(!crossbow_archer_unit::PublishedStats());
    UNSCOPED_INFO("Lua publishes the unit with its stats");
    REQUIRE(publish("attack=4, defense=2, production=40").published);
    const auto stats = crossbow_archer_unit::PublishedStats();
    REQUIRE((stats && stats->attack == 4 && stats->defense == 2 && stats->production == 40));
    UNSCOPED_INFO("replay is idempotent, a different stat or rule ID conflicts, and the published unit stays");
    REQUIRE(publish("attack=4, defense=2, production=40").published);
    REQUIRE_FALSE(publish("attack=5, defense=2, production=40").published);
    REQUIRE_FALSE(publish("attack=4, defense=2, production=40", "second").published);
    REQUIRE((crossbow_archer_unit::RuleCount() == 1 && crossbow_archer_unit::PublishedStats()->attack == 4));
    REQUIRE(crossbow_archer_unit::PublishedBody().empty());
    reset();
    UNSCOPED_INFO("an optional body names the manifest every Crossbow Archer loads");
    REQUIRE(publish("attack=4, defense=2, production=40, body='crossbow_archer.xml'").published);
    REQUIRE(crossbow_archer_unit::PublishedBody() == "crossbow_archer.xml");
    reset();
    const auto badBody = publish("attack=4, defense=2, production=40, body='crossbow archer.xml'");
    REQUIRE_FALSE(badBody.published);
    REQUIRE(badBody.message.find("field body") != std::string::npos);
    reset();
    UNSCOPED_INFO("out-of-range and missing fields are refused with the field named");
    for (const auto& [fields, field] : std::vector<std::pair<std::string, std::string>>{ { "attack=128, defense=2, production=40", "field attack" },
                                                                                         { "attack=-1, defense=2, production=40", "field attack" },
                                                                                         { "attack=4, defense=128, production=40", "field defense" },
                                                                                         { "attack=4, defense=2, production=0", "field production" },
                                                                                         { "attack=4, defense=2, production=42", "field production" },
                                                                                         { "attack=4, defense=2, production=640", "field production" },
                                                                                         { "attack=4, defense=2", "production" } })
    {
        const auto result = publish(fields);
        INFO(fields);
        REQUIRE_FALSE(result.published);
        REQUIRE(result.message.find(field) != std::string::npos);
    }
    UNSCOPED_INFO("the largest values are accepted");
    REQUIRE(publish("attack=127, defense=127, production=635").published);
    REQUIRE(crossbow_archer_unit::PublishedStats()->production == 635);
}

void TestEraUnitAbility()
{
    reset();
    const std::vector<std::string> declared{ "era_unit_ability", "nation_select_text" };
    const auto                     publishSource = [&](const std::string& source)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode(source) });
    };
    const std::string source =
        "return { provider_id='test.archers', rules={ "
        "{ id='china-ancient-archers', kind='era_unit_ability', civilization='chinese', unlock_era='ancient', ability='archers_plus_one_attack' }, "
        "{ id='china-ancient-archers-text', kind='nation_select_text', surface='era_ability', civilization='chinese', unlock_era='ancient', ability='archers_plus_one_attack', text='Archers +1 Attack' } } }";

    UNSCOPED_INFO("China's native Ancient cell is untouched without a rule");
    EraAbilityCellEvaluation cell{};
    REQUIRE(unique_era_abilities::TryEvaluate(CIVILIZATION_CHINESE, UNLOCK_ERA_ANCIENT, ERA_ABILITY_NEW_CITIES_PLUS_ONE_POPULATION, cell));
    REQUIRE((cell.effectiveAbility == ERA_ABILITY_NEW_CITIES_PLUS_ONE_POPULATION && cell.replacementCount == 0));

    UNSCOPED_INFO("Lua publishes the replacement and its Nation Select text");
    REQUIRE(publishSource(source).published);
    REQUIRE(unique_era_abilities::TryEvaluate(CIVILIZATION_CHINESE, UNLOCK_ERA_ANCIENT, ERA_ABILITY_NEW_CITIES_PLUS_ONE_POPULATION, cell));
    REQUIRE((cell.effectiveAbility == ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK && cell.replacementCount == 1 && (cell.statusFlags & ERA_ABILITY_EVALUATION_REPLACED) != 0));
    NationSelectTextEvaluation text{};
    REQUIRE(nation_select_text::TryEvaluateEraText(CIVILIZATION_CHINESE, UNLOCK_ERA_ANCIENT, ERA_ABILITY_NEW_CITIES_PLUS_ONE_POPULATION, text));
    REQUIRE(std::string(text.text) == "Archers +1 Attack");
    UNSCOPED_INFO("other civilizations and eras keep their native cells");
    REQUIRE(unique_era_abilities::TryEvaluate(CIVILIZATION_ROMAN, UNLOCK_ERA_ANCIENT, ERA_ABILITY_ROADS_HALF_COST, cell));
    REQUIRE(cell.effectiveAbility == ERA_ABILITY_ROADS_HALF_COST);
    REQUIRE(unique_era_abilities::TryEvaluate(CIVILIZATION_CHINESE, UNLOCK_ERA_MEDIEVAL, ERA_ABILITY_LITERACY, cell));
    REQUIRE(cell.effectiveAbility == ERA_ABILITY_LITERACY);

    const auto before = snapshot();
    UNSCOPED_INFO("identical replay is idempotent");
    REQUIRE((publishSource(source).published && snapshot() == before));

    const auto rejectEdit = [&](const std::string& edit, ModScriptStage stage, std::string_view diagnostic)
    {
        const auto result = publishSource("local function declarations()\n" + source + "\nend\nlocal bundle = declarations()\n" + edit + "\nreturn bundle");
        UNSCOPED_INFO("invalid era unit ability bundle left all registries intact: " << result.message);
        REQUIRE((!result.published && result.stage == stage && result.message.find(diagnostic) != std::string::npos && snapshot() == before));
    };
    rejectEdit("bundle.rules[1].ability = 'knowledge_of_horseback_riding'", ModScriptStage::kSchema, "field ability: unsupported value; supported values: archers_plus_one_attack");
    rejectEdit("bundle.rules[1].ability = 'archers'", ModScriptStage::kSchema, "field ability: unsupported value");
    rejectEdit("bundle.rules[1].technology = 'horseback_riding'", ModScriptStage::kSchema, "field technology: unknown field");
    rejectEdit("bundle.rules[1].unlock_era = 'medieval'", ModScriptStage::kSchema, "field unlock_era");
    rejectEdit("bundle.rules[1].civilization = 'china'", ModScriptStage::kSchema, "field civilization");
    rejectEdit("bundle.rules[1].ability = nil", ModScriptStage::kSchema, "ability");
    UNSCOPED_INFO("the kind must be declared");
    const std::vector<std::string> undeclared{ "nation_select_text" };
    const auto                     missing = host->Publish({ "package", "main.lua", "rerevved.rules", 1, undeclared, decode(source) });
    REQUIRE((!missing.published && missing.stage == ModScriptStage::kSchema && snapshot() == before));

    reset();
    for (const char* civilization : { "aztec", "roman", "greek", "mongolian", "chinese" })
    {
        const auto result = publishSource(std::string("return { provider_id='test.civs', rules={ { id='archers-") + civilization + "', kind='era_unit_ability', civilization='" + std::string(civilization) + "', unlock_era='ancient', ability='archers_plus_one_attack' } } }");
        UNSCOPED_INFO(civilization << ": " << result.message);
        REQUIRE(result.published);
    }
}

void TestCityFoundingUnit()
{
    reset();
    UNSCOPED_INFO("Lua founding rule defaults off");
    REQUIRE(!city_founding_unit::IsEnabled());
    const std::vector<std::string> declared{ "terrain_yield", "city_founding_unit" };
    const auto                     publishSource = [&](const std::string& source)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode(source) });
    };
    const std::string source = "return { provider_id='test.founding', rules={ { id='militia', kind='city_founding_unit', unit='militia', upgrades={'loyalty'} } } }";
    UNSCOPED_INFO("Lua enables city founding unit with Loyalty");
    REQUIRE((publishSource(source).published && city_founding_unit::IsEnabled()));
    const auto before = snapshot();
    UNSCOPED_INFO("Lua founding replay is idempotent");
    REQUIRE((publishSource(source).published && snapshot() == before));
    const auto rejectEdit = [&](const std::string& edit, ModScriptStage stage, std::string_view diagnostic)
    {
        const auto result = publishSource("local function declarations()\n" + source + "\nend\nlocal bundle = declarations()\n" + edit + "\nreturn bundle");
        UNSCOPED_INFO("invalid founding bundle left all registries intact: " << result.message);
        REQUIRE((!result.published && result.stage == stage && result.message.find(diagnostic) != std::string::npos && snapshot() == before));
    };
    rejectEdit("bundle.provider_id = 'other.founding'; bundle.rules[2] = { id='hill', kind='terrain_yield', terrain='hill', component='production', operation='add', value=1 }",
               ModScriptStage::kPublish,
               "conflicting rule identity");
    rejectEdit("bundle.rules[1].upgrades = {'veteran'}", ModScriptStage::kSchema, "field upgrades: unsupported value; supported values: loyalty");
    rejectEdit("bundle.rules[1].upgrades = {}", ModScriptStage::kSchema, "field upgrades: expected dense array containing one upgrade; supported values: loyalty");
    rejectEdit("bundle.rules[1].upgrades = {[2]='loyalty'}", ModScriptStage::kSchema, "field upgrades:");
    rejectEdit("bundle.rules[1].unit = 'warrior'", ModScriptStage::kSchema, "field unit: unsupported value; supported values: militia");
    rejectEdit("bundle.rules[1].kind = 'founding_militia'", ModScriptStage::kSupport, "field kind: unsupported kind founding_militia");
    rejectEdit("bundle.rules[1].enable = false", ModScriptStage::kSchema, "field enable: unknown field");
    const std::vector<std::string> undeclared{ "terrain_yield" };
    const auto                     missing = host->Publish({ "package", "main.lua", "rerevved.rules", 1, undeclared, decode(source) });
    UNSCOPED_INFO("founding kind must be declared");
    REQUIRE((!missing.published && missing.stage == ModScriptStage::kSchema && snapshot() == before));
}

void TestNavalCityAttack()
{
    reset();
    UNSCOPED_INFO("Lua naval rule defaults off");
    REQUIRE(!naval_city_attack::IsEnabled());
    const std::vector<std::string> declared{ "terrain_yield", "naval_city_attack" };
    const auto                     publishSource = [&](const std::string& source)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode(source) });
    };
    const std::string source = "return { provider_id='test.naval', rules = { { id='naval-attack', kind='naval_city_attack' } } }";
    UNSCOPED_INFO("Lua enables naval city attack with no selector fields");
    REQUIRE((publishSource(source).published && naval_city_attack::IsEnabled() && naval_city_attack::RuleCount() == 1));
    const auto before = snapshot();
    UNSCOPED_INFO("Lua naval replay is idempotent");
    REQUIRE((publishSource(source).published && snapshot() == before && naval_city_attack::RuleCount() == 1));
    const auto rejectEdit = [&](const std::string& edit, ModScriptStage stage, std::string_view diagnostic)
    {
        const auto result = publishSource("local function declarations()\n" + source + "\nend\nlocal bundle = declarations()\n" + edit + "\nreturn bundle");
        UNSCOPED_INFO("invalid naval bundle left all registries intact: " << result.message);
        REQUIRE((!result.published && result.stage == stage && result.message.find(diagnostic) != std::string::npos && snapshot() == before));
    };
    rejectEdit("bundle.rules[1].enable = true", ModScriptStage::kSchema, "field enable: unknown field");
    rejectEdit("bundle.rules[1].unit = 'militia'", ModScriptStage::kSchema, "field unit: unknown field");
    rejectEdit("bundle.rules[1].civilization = 'aztec'", ModScriptStage::kSchema, "field civilization: unknown field");
    rejectEdit("bundle.rules[1].id = 'Naval'", ModScriptStage::kSchema, "field id: expected 1..63 ID bytes");
    rejectEdit("bundle.rules[1].kind = 'naval_attack'", ModScriptStage::kSupport, "field kind: unsupported kind naval_attack");
    rejectEdit("bundle.provider_id = 'Test.naval'", ModScriptStage::kSchema, "field provider_id: expected 1..63 ID bytes");
    // A later invalid record keeps the valid naval rule of the same bundle unpublished.
    rejectEdit("bundle.provider_id = 'other.naval'; bundle.rules[2] = { id='hill', kind='terrain_yield', terrain='plains', component='production', operation='add', value=1 }",
               ModScriptStage::kSchema,
               "field terrain");
    const std::vector<std::string> undeclared{ "terrain_yield" };
    const auto                     missing = host->Publish({ "package", "main.lua", "rerevved.rules", 1, undeclared, decode(source) });
    UNSCOPED_INFO("naval kind must be declared");
    REQUIRE((!missing.published && missing.stage == ModScriptStage::kSchema && snapshot() == before));
}

void TestShoreShipAttack()
{
    reset();
    UNSCOPED_INFO("Lua shore rule defaults off");
    REQUIRE(!shore_ship_attack::IsEnabled());
    const std::vector<std::string> declared{ "terrain_yield", "shore_ship_attack" };
    const auto                     publishSource = [&](const std::string& source)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode(source) });
    };
    const std::string source = "return { provider_id='test.shore', rules = { { id='shore-attack', kind='shore_ship_attack', units={'archer','catapult'} } } }";
    UNSCOPED_INFO("Lua enables shore ship attack for the listed units");
    REQUIRE((publishSource(source).published && shore_ship_attack::EffectiveUnitMask() == ((1u << 9) | (1u << 16)) && shore_ship_attack::RuleCount() == 1));
    const auto before = snapshot();
    UNSCOPED_INFO("Lua shore replay is idempotent");
    REQUIRE((publishSource(source).published && snapshot() == before && shore_ship_attack::RuleCount() == 1));
    const auto rejectEdit = [&](const std::string& edit, ModScriptStage stage, std::string_view diagnostic)
    {
        const auto result = publishSource("local function declarations()\n" + source + "\nend\nlocal bundle = declarations()\n" + edit + "\nreturn bundle");
        UNSCOPED_INFO("invalid shore bundle left all registries intact: " << result.message);
        REQUIRE((!result.published && result.stage == stage && result.message.find(diagnostic) != std::string::npos && snapshot() == before));
    };
    const std::string supported = "supported values: warrior, legion, archer, riflemen, modern_infantry, horsemen, knights, tank, phalanx, catapult, cannon, artillery";
    const std::string shape     = "field units: expected dense array of 1 to 12 distinct units; " + supported;
    rejectEdit("bundle.rules[1].units = {}", ModScriptStage::kSchema, shape);
    rejectEdit("bundle.rules[1].units = nil", ModScriptStage::kSchema, "field units: required");
    rejectEdit("bundle.rules[1].units = 'archer'", ModScriptStage::kSchema, shape);
    rejectEdit("bundle.rules[1].units = {[2]='archer'}", ModScriptStage::kSchema, shape);
    rejectEdit("bundle.rules[1].units = {9}", ModScriptStage::kSchema, shape);
    rejectEdit("bundle.rules[1].units = {'warrior','legion','archer','riflemen','modern_infantry','horsemen','knights','tank','phalanx','catapult','cannon','artillery','warrior'}", ModScriptStage::kSchema, shape);
    rejectEdit("bundle.rules[1].units = {'archer','spy'}", ModScriptStage::kSchema, "field units: unsupported value; " + supported);
    rejectEdit("bundle.rules[1].units = {'Archer'}", ModScriptStage::kSchema, "field units: unsupported value; " + supported);
    rejectEdit("bundle.rules[1].units = {'archer','catapult','archer'}", ModScriptStage::kSchema, "field units: duplicate value archer; " + supported);
    rejectEdit("bundle.rules[1].unit = 'archer'", ModScriptStage::kSchema, "field unit: unknown field");
    rejectEdit("bundle.rules[1].kind = 'shore_attack'", ModScriptStage::kSupport, "field kind: unsupported kind shore_attack");
    rejectEdit("bundle.rules[1].units = {'archer'}", ModScriptStage::kPublish, "conflicting rule identity");
    const std::vector<std::string> undeclared{ "terrain_yield" };
    const auto                     missing = host->Publish({ "package", "main.lua", "rerevved.rules", 1, undeclared, decode(source) });
    UNSCOPED_INFO("shore kind must be declared");
    REQUIRE((!missing.published && missing.stage == ModScriptStage::kSchema && snapshot() == before));
}

void TestUnitStealth()
{
    reset();
    UNSCOPED_INFO("Lua stealth rule defaults off");
    REQUIRE(!unit_stealth::IsEnabled());
    const std::vector<std::string> declared{ "terrain_yield", "unit_stealth" };
    const auto                     publishSource = [&](const std::string& source)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode(source) });
    };
    const std::string source = "return { provider_id='test.stealth', rules = { { id='submarine-stealth', kind='unit_stealth', units={'submarine','battleship'}, detectors={'battleship'}, movement=2 } } }";
    UNSCOPED_INFO("Lua enables stealth for the listed units");
    REQUIRE((publishSource(source).published && unit_stealth::EffectiveUnitMask() == ((1u << 19) | (1u << 23)) && unit_stealth::EffectiveDetectorMask() == (1u << 23) && unit_stealth::MovementBonus(19) == 2 && unit_stealth::RuleCount() == 1));
    const auto before = snapshot();
    UNSCOPED_INFO("Lua stealth replay is idempotent");
    REQUIRE((publishSource(source).published && snapshot() == before && unit_stealth::RuleCount() == 1));
    const auto rejectEdit = [&](const std::string& edit, ModScriptStage stage, std::string_view diagnostic)
    {
        const auto result = publishSource("local function declarations()\n" + source + "\nend\nlocal bundle = declarations()\n" + edit + "\nreturn bundle");
        UNSCOPED_INFO("invalid stealth bundle left all registries intact: " << result.message);
        REQUIRE((!result.published && result.stage == stage && result.message.find(diagnostic) != std::string::npos && snapshot() == before));
    };
    const std::string supported = "supported values: warrior, legion, archer, riflemen, modern_infantry, horsemen, knights, tank, phalanx, catapult, cannon, artillery, submarine, battleship";
    const std::string units     = "field units: expected dense array of 1 to 14 distinct units; " + supported;
    const std::string detectors = "field detectors: expected dense array of 0 to 14 distinct units; " + supported;
    rejectEdit("bundle.rules[1].units = {}", ModScriptStage::kSchema, units);
    rejectEdit("bundle.rules[1].units = nil", ModScriptStage::kSchema, "field units: required");
    rejectEdit("bundle.rules[1].units = {'galley'}", ModScriptStage::kSchema, "field units: unsupported value; " + supported);
    rejectEdit("bundle.rules[1].units = {'submarine','submarine'}", ModScriptStage::kSchema, "field units: duplicate value submarine; " + supported);
    rejectEdit("bundle.rules[1].detectors = nil", ModScriptStage::kSchema, "field detectors: required");
    rejectEdit("bundle.rules[1].detectors = 'battleship'", ModScriptStage::kSchema, detectors);
    rejectEdit("bundle.rules[1].detectors = {[2]='battleship'}", ModScriptStage::kSchema, detectors);
    rejectEdit("bundle.rules[1].detectors = {'spy'}", ModScriptStage::kSchema, "field detectors: unsupported value; " + supported);
    rejectEdit("bundle.rules[1].detectors = {'tank','tank'}", ModScriptStage::kSchema, "field detectors: duplicate value tank; " + supported);
    rejectEdit("bundle.rules[1].movement = nil", ModScriptStage::kSchema, "field movement: required");
    rejectEdit("bundle.rules[1].movement = 'two'", ModScriptStage::kSchema, "field movement");
    rejectEdit("bundle.rules[1].movement = 4", ModScriptStage::kSchema, "field movement: expected integer 0 to 3");
    rejectEdit("bundle.rules[1].movement = -1", ModScriptStage::kSchema, "field movement: expected integer 0 to 3");
    rejectEdit("bundle.rules[1].unit = 'submarine'", ModScriptStage::kSchema, "field unit: unknown field");
    rejectEdit("bundle.rules[1].kind = 'unit_stealth_rule'", ModScriptStage::kSupport, "field kind: unsupported kind unit_stealth_rule");
    rejectEdit("bundle.rules[1].movement = 3", ModScriptStage::kPublish, "conflicting rule identity");
    const auto emptyDetectors = publishSource("return { provider_id='test.stealth-empty', rules = { { id='empty', kind='unit_stealth', units={'submarine'}, detectors={}, movement=0 } } }");
    UNSCOPED_INFO("an empty detector list is accepted and the movement stays the largest: " << emptyDetectors.message);
    REQUIRE((emptyDetectors.published && unit_stealth::RuleCount() == 2 && unit_stealth::EffectiveDetectorMask() == (1u << 23) && unit_stealth::MovementBonus(19) == 2));
    const std::vector<std::string> undeclared{ "terrain_yield" };
    const auto                     missing = host->Publish({ "package", "main.lua", "rerevved.rules", 1, undeclared, decode(source) });
    UNSCOPED_INFO("stealth kind must be declared");
    REQUIRE((!missing.published && missing.stage == ModScriptStage::kSchema && unit_stealth::RuleCount() == 2));
}

void TestNavalAirRank()
{
    reset();
    UNSCOPED_INFO("Lua rank rule defaults off");
    REQUIRE(!naval_air_rank::IsEnabled());
    const std::vector<std::string> declared{ "terrain_yield", "naval_air_rank" };
    const auto                     publishSource = [&](const std::string& source)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode(source) });
    };
    const std::string source = "return { provider_id='test.rank', rules = { { id='rank-gain', kind='naval_air_rank' } } }";
    UNSCOPED_INFO("Lua enables naval and air rank with no selector fields");
    REQUIRE((publishSource(source).published && naval_air_rank::IsEnabled() && naval_air_rank::RuleCount() == 1));
    const auto before = snapshot();
    UNSCOPED_INFO("Lua rank replay is idempotent");
    REQUIRE((publishSource(source).published && snapshot() == before && naval_air_rank::RuleCount() == 1));
    const auto rejectEdit = [&](const std::string& edit, ModScriptStage stage, std::string_view diagnostic)
    {
        const auto result = publishSource("local function declarations()\n" + source + "\nend\nlocal bundle = declarations()\n" + edit + "\nreturn bundle");
        UNSCOPED_INFO("invalid rank bundle left all registries intact: " << result.message);
        REQUIRE((!result.published && result.stage == stage && result.message.find(diagnostic) != std::string::npos && snapshot() == before));
    };
    rejectEdit("bundle.rules[1].enable = true", ModScriptStage::kSchema, "field enable: unknown field");
    rejectEdit("bundle.rules[1].unit = 'militia'", ModScriptStage::kSchema, "field unit: unknown field");
    rejectEdit("bundle.rules[1].civilization = 'aztec'", ModScriptStage::kSchema, "field civilization: unknown field");
    rejectEdit("bundle.rules[1].id = 'Rank'", ModScriptStage::kSchema, "field id: expected 1..63 ID bytes");
    rejectEdit("bundle.rules[1].kind = 'rank_gain'", ModScriptStage::kSupport, "field kind: unsupported kind rank_gain");
    rejectEdit("bundle.provider_id = 'Test.rank'", ModScriptStage::kSchema, "field provider_id: expected 1..63 ID bytes");
    // A later invalid record keeps the valid rank rule of the same bundle unpublished.
    rejectEdit("bundle.provider_id = 'other.rank'; bundle.rules[2] = { id='hill', kind='terrain_yield', terrain='plains', component='production', operation='add', value=1 }",
               ModScriptStage::kSchema,
               "field terrain");
    const std::vector<std::string> undeclared{ "terrain_yield" };
    const auto                     missing = host->Publish({ "package", "main.lua", "rerevved.rules", 1, undeclared, decode(source) });
    UNSCOPED_INFO("rank kind must be declared");
    REQUIRE((!missing.published && missing.stage == ModScriptStage::kSchema && snapshot() == before));

    reset();
    UNSCOPED_INFO("a rank rule without classes covers both classes");
    REQUIRE((publishSource(source).published && naval_air_rank::EnabledClasses() == naval_air_rank::kClassAll));
    reset();
    const std::string shipSource = "return { provider_id='test.rank', rules = { { id='ship-rank', kind='naval_air_rank', classes={'ship'} } } }";
    UNSCOPED_INFO("Lua enables rank for the listed class only");
    REQUIRE(publishSource(shipSource).published);
    const auto classes = naval_air_rank::EnabledClasses();
    REQUIRE(classes == naval_air_rank::kClassShip);
    REQUIRE(naval_air_rank::RankGateFlags(classes, 21, 0x1A) == 0);
    REQUIRE(naval_air_rank::RankGateFlags(classes, 25, 0xC) == 0x4);
    const auto shipBefore = snapshot();
    UNSCOPED_INFO("Lua classes replay is idempotent");
    REQUIRE((publishSource(shipSource).published && snapshot() == shipBefore && naval_air_rank::RuleCount() == 1));
    const std::string planeSource = "return { provider_id='test.rank', rules = { { id='plane-rank', kind='naval_air_rank', classes={'plane'} } } }";
    UNSCOPED_INFO("rank rules from separate packages union their classes");
    REQUIRE(publishSource(planeSource).published);
    REQUIRE(naval_air_rank::EnabledClasses() == naval_air_rank::kClassAll);
    reset();
    REQUIRE(publishSource(shipSource).published);
    const auto classesBefore = snapshot();
    const auto rejectClasses = [&](const std::string& value, std::string_view diagnostic)
    {
        const auto result = publishSource("local function declarations()\n" + shipSource + "\nend\nlocal bundle = declarations()\nbundle.rules[1].classes = " + value + "\nreturn bundle");
        UNSCOPED_INFO("invalid classes left all registries intact: " << result.message);
        REQUIRE((!result.published && result.stage == ModScriptStage::kSchema && result.message.find(diagnostic) != std::string::npos && snapshot() == classesBefore));
    };
    const std::string supportedClasses = "supported values: ship, plane";
    const std::string classesShape     = "field classes: expected dense array of 1 to 2 distinct classes; " + supportedClasses;
    rejectClasses("{}", classesShape);
    rejectClasses("'ship'", classesShape);
    rejectClasses("{[2]='ship'}", classesShape);
    rejectClasses("{'ship','plane','ship'}", classesShape);
    rejectClasses("{7}", classesShape);
    rejectClasses("{'boat'}", "field classes: unsupported value; " + supportedClasses);
    rejectClasses("{'Ship'}", "field classes: unsupported value; " + supportedClasses);
    rejectClasses("{'ship','ship'}", "field classes: duplicate value ship; " + supportedClasses);
}

void TestNavalAirUpgrade()
{
    reset();
    UNSCOPED_INFO("Lua upgrade rules default to none");
    REQUIRE(naval_air_upgrade::Current() == nullptr);
    const std::vector<std::string> declared{ "terrain_yield", "naval_air_upgrade", "naval_air_rank" };
    const auto                     publishSource = [&](const std::string& source)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode(source) });
    };
    const std::string source =
        "return { provider_id='test.upgrade', rules = { { id='ship-attack', kind='naval_air_upgrade', class='ship', slot=0, name='Broadside', "
        "moniker='Broadside', description='Stronger guns against cities.', icon='blitz', effect='attack_percent', amount=25, against='city' } } }";
    UNSCOPED_INFO("Lua publishes one upgrade with every field");
    REQUIRE(publishSource(source).published);
    const auto* published = naval_air_upgrade::Current();
    REQUIRE(published != nullptr);
    const auto* rule = published->Find(naval_air_upgrade::kClassShip, 0);
    REQUIRE(rule != nullptr);
    REQUIRE((rule->effect == naval_air_upgrade::kEffectAttackPercent && rule->against == naval_air_upgrade::kAgainstCity && rule->amount == 25 && rule->icon == 0));
    REQUIRE((std::string(rule->name) == "Broadside" && std::string(rule->moniker) == "Broadside" && std::string(rule->description) == "Stronger guns against cities."));
    REQUIRE(published->Find(naval_air_upgrade::kClassPlane, 0) == nullptr);
    UNSCOPED_INFO("the rules stay inert until a rank rule is published");
    REQUIRE(naval_air_upgrade::Active() == nullptr);
    const auto before = snapshot();
    UNSCOPED_INFO("Lua upgrade replay is idempotent");
    REQUIRE((publishSource(source).published && snapshot() == before && naval_air_upgrade::RuleCount() == 1));
    const auto rejectEdit = [&](const std::string& edit, ModScriptStage stage, std::string_view diagnostic)
    {
        const auto result = publishSource("local function declarations()\n" + source + "\nend\nlocal bundle = declarations()\n" + edit + "\nreturn bundle");
        UNSCOPED_INFO("invalid upgrade bundle left all registries intact: " << result.message);
        REQUIRE((!result.published && result.stage == stage && result.message.find(diagnostic) != std::string::npos && snapshot() == before));
    };
    rejectEdit("bundle.rules[1].enable = true", ModScriptStage::kSchema, "field enable: unknown field");
    rejectEdit("bundle.rules[1].class = 'tank'", ModScriptStage::kSchema, "field class: unsupported value");
    // Only lowercase letters, digits and underscores up to 23 bytes are package keys.
    for (const std::string& icon : std::vector<std::string>{ "Sword", "", "sas-ship-armor", "sas ship", std::string(24, 'a') })
    {
        rejectEdit("bundle.rules[1].icon = '" + icon + "'", ModScriptStage::kSchema, "field icon: unsupported value");
    }
    rejectEdit("bundle.rules[1].effect = 'speed'", ModScriptStage::kSchema, "field effect: unsupported value");
    rejectEdit("bundle.rules[1].against = 'sea'", ModScriptStage::kSchema, "field against: unsupported value");
    rejectEdit("bundle.rules[1].against = nil", ModScriptStage::kSchema, "field against: required for a percent effect");
    rejectEdit("bundle.rules[1].against = 'any'; bundle.rules[1].effect = 'movement'", ModScriptStage::kSchema, "field against: not allowed for this effect");
    rejectEdit("bundle.rules[1].effect = 'naval_support_percent'", ModScriptStage::kSchema, "field against: not allowed for this effect");
    rejectEdit("bundle.rules[1].effect = 'capture_percent'", ModScriptStage::kSchema, "field against: not allowed for this effect");
    rejectEdit("bundle.rules[1].effect = 'capture_percent'; bundle.rules[1].against = nil; bundle.rules[1].class = 'plane'", ModScriptStage::kSchema, "field class: capture_percent requires ship");
    rejectEdit("bundle.rules[1].effect = 'capture_percent'; bundle.rules[1].against = nil; bundle.rules[1].amount = 0", ModScriptStage::kSchema, "field amount: expected 1..100 for capture_percent");
    rejectEdit("bundle.rules[1].effect = 'capture_percent'; bundle.rules[1].against = nil; bundle.rules[1].amount = 101", ModScriptStage::kSchema, "field amount: expected 1..100 for capture_percent");
    rejectEdit("bundle.rules[1].effect = 'defense_percent'", ModScriptStage::kSchema, "field against: defense_percent cannot target a city");
    rejectEdit("bundle.rules[1].slot = 6", ModScriptStage::kSchema, "field slot: expected 0..5");
    rejectEdit("bundle.rules[1].slot = -1", ModScriptStage::kSchema, "field slot: expected 0..5");
    rejectEdit("bundle.rules[1].slot = 1.5", ModScriptStage::kSchema, "field slot: expected finite integral");
    rejectEdit("bundle.rules[1].slot = '1'", ModScriptStage::kSchema, "field slot: expected integer");
    rejectEdit("bundle.rules[1].amount = 1001", ModScriptStage::kSchema, "field amount: expected -1000..1000");
    rejectEdit("bundle.rules[1].name = ''", ModScriptStage::kSchema, "field name: expected 1..24 printable ASCII bytes");
    rejectEdit("bundle.rules[1].name = '" + std::string(25, 'n') + "'", ModScriptStage::kSchema, "field name: expected 1..24 printable ASCII bytes");
    rejectEdit("bundle.rules[1].moniker = nil", ModScriptStage::kSchema, "field moniker: required");
    rejectEdit("bundle.rules[1].moniker = 'caf\\195\\169'", ModScriptStage::kSchema, "field moniker: expected 1..24 printable ASCII bytes");
    rejectEdit("bundle.rules[1].description = '" + std::string(101, 'd') + "'", ModScriptStage::kSchema, "field description: expected 1..100 printable ASCII bytes");
    rejectEdit("bundle.rules[1].description = 'two\\nlines'", ModScriptStage::kSchema, "field description: expected 1..100 printable ASCII bytes");
    rejectEdit("bundle.rules[1].class = nil", ModScriptStage::kSchema, "field class: required");
    // One rule per class and slot, reported when the registries commit.
    rejectEdit("bundle.rules[2] = { id='ship-again', kind='naval_air_upgrade', class='ship', slot=0, name='Again', moniker='Again', description='Duplicate.', icon='scout', effect='movement', amount=1 }",
               ModScriptStage::kPublish,
               "native result -12");
    // A later invalid record keeps the valid upgrade of the same bundle unpublished.
    rejectEdit("bundle.provider_id = 'other.upgrade'; bundle.rules[2] = { id='hill', kind='terrain_yield', terrain='plains', component='production', operation='add', value=1 }",
               ModScriptStage::kSchema,
               "field terrain");
    const std::string movement =
        "return { provider_id='test.move', rules = { { id='plane-move', kind='naval_air_upgrade', class='plane', slot=5, name='Afterburner', "
        "moniker='Afterburner', description='One more tile.', icon='march', effect='movement', amount=1 } } }";
    UNSCOPED_INFO("a movement upgrade needs no target and a plane slot is independent of a ship slot");
    REQUIRE(publishSource(movement).published);
    REQUIRE(naval_air_upgrade::RuleCount() == 2);
    REQUIRE(naval_air_upgrade::Current()->Find(naval_air_upgrade::kClassShip, 0) != nullptr);
    const auto* plane = naval_air_upgrade::Current()->Find(naval_air_upgrade::kClassPlane, 5);
    REQUIRE((plane != nullptr && plane->against == naval_air_upgrade::kAgainstNone && plane->amount == 1));
    const std::string packaged =
        "return { provider_id='test.pack', rules = { { id='plane-armor', kind='naval_air_upgrade', class='plane', slot=4, name='Armor', "
        "moniker='Armor', description='Heavier plating.', icon='nau_ship_armor', effect='movement', amount=1 }, "
        "{ id='ship-scout', kind='naval_air_upgrade', class='ship', slot=3, name='Scout', moniker='Scout', description='Native icon.', icon='scout', effect='movement', amount=1 } } }";
    UNSCOPED_INFO("a package key reaches the published rule and a native token keeps its position");
    REQUIRE(publishSource(packaged).published);
    const auto* armor = naval_air_upgrade::Current()->Find(naval_air_upgrade::kClassPlane, 4);
    REQUIRE((armor != nullptr && armor->icon == naval_air_upgrade::kIconPackage && std::string(armor->iconKey) == "nau_ship_armor"));
    const auto* scout = naval_air_upgrade::Current()->Find(naval_air_upgrade::kClassShip, 3);
    REQUIRE((scout != nullptr && scout->icon == 8 && scout->iconKey[0] == '\0'));
    const std::string capture =
        "return { provider_id='test.capture', rules = { { id='ship-capture', kind='naval_air_upgrade', class='ship', slot=4, name='Prize', "
        "moniker='Prize', description='A chance to take the sunk ship.', icon='scout', effect='capture_percent', amount=40 } } }";
    UNSCOPED_INFO("a capture upgrade needs a ship slot and no target");
    REQUIRE(publishSource(capture).published);
    const auto* prize = naval_air_upgrade::Current()->Find(naval_air_upgrade::kClassShip, 4);
    REQUIRE((prize != nullptr && prize->effect == naval_air_upgrade::kEffectCapturePercent && prize->against == naval_air_upgrade::kAgainstNone && prize->amount == 40));
    const std::vector<std::string> undeclared{ "terrain_yield" };
    const auto                     missing = host->Publish({ "package", "main.lua", "rerevved.rules", 1, undeclared, decode(source) });
    UNSCOPED_INFO("upgrade kind must be declared");
    REQUIRE((!missing.published && missing.stage == ModScriptStage::kSchema));
}

void TestOwnedValues()
{
    reset();
    const auto before = snapshot();
    // The SDK rejects these while decoding; the host also defends its public owned-value boundary.
    for (double number : { std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN() })
    {
        auto  value        = decode(scripts[0]);
        auto& numberValue  = ownedField(ownedField(value, "rules").entries[0].value, "value");
        numberValue.type   = ModScriptValue::Type::kNumber;
        numberValue.number = number;
        const auto result  = publish(value);
        UNSCOPED_INFO("nonfinite owned number");
        REQUIRE((!result.published && result.stage == ModScriptStage::kSchema));
    }
    auto  value = decode(scripts[0]);
    auto& key   = ownedField(value, "rules").entries[0].key;
    key.type    = ModScriptValue::Type::kNumber;
    key.number  = 1.5;
    auto result = publish(value);
    UNSCOPED_INFO("noninteger owned key");
    REQUIRE((!result.published && result.stage == ModScriptStage::kSchema));
    value = decode(scripts[0]);
    value.entries.push_back(value.entries.front());
    result = publish(value);
    UNSCOPED_INFO("duplicate owned field");
    REQUIRE((!result.published && result.stage == ModScriptStage::kSchema));
    const auto decoded = rex::system::RunModScript("main.lua", mutate(0, "bundle.rules[1.5] = bundle.rules[1]"));
    UNSCOPED_INFO("SDK noninteger key rejection");
    REQUIRE((!decoded.ok && decoded.error.stage == ModScriptStage::kDecode));
    UNSCOPED_INFO("owned validation published nothing");
    REQUIRE(snapshot() == before);
}

void TestBuildingVeteran()
{
    reset();
    UNSCOPED_INFO("Lua veteran rule defaults off");
    REQUIRE(!building_veteran::IsEnabled());
    const std::vector<std::string> declared{ "terrain_yield", "building_veteran" };
    const auto                     publishSource = [&](const std::string& source)
    {
        return host->Publish({ "package", "main.lua", "rerevved.rules", 1, declared, decode(source) });
    };
    const std::string source = "return { provider_id='test.veteran', rules = { { id='harbor-veteran', kind='building_veteran', building='harbor', class='ship' } } }";
    UNSCOPED_INFO("Lua enables Veteran rank for ships built in a Harbor city");
    REQUIRE((publishSource(source).published && building_veteran::RuleCount() == 1));
    const auto masks = building_veteran::EffectiveMasks();
    REQUIRE((masks.ship == 0x2000 && masks.plane == 0));
    UNSCOPED_INFO("the published rule raises a ship and leaves a land unit native");
    REQUIRE(building_veteran::VeteranRank(masks, 22, 0x2000, 1) == 2);
    REQUIRE(building_veteran::VeteranRank(masks, 5, 0x2000, 1) == 1);
    const auto before = snapshot();
    UNSCOPED_INFO("Lua veteran replay is idempotent");
    REQUIRE((publishSource(source).published && snapshot() == before && building_veteran::RuleCount() == 1));
    const auto rejectEdit = [&](const std::string& edit, ModScriptStage stage, std::string_view diagnostic)
    {
        const auto result = publishSource("local function declarations()\n" + source + "\nend\nlocal bundle = declarations()\n" + edit + "\nreturn bundle");
        UNSCOPED_INFO("invalid veteran bundle left all registries intact: " << result.message);
        REQUIRE((!result.published && result.stage == stage && result.message.find(diagnostic) != std::string::npos && snapshot() == before));
    };
    const std::string buildings = "supported values: harbor";
    const std::string classes   = "supported values: ship, plane";
    rejectEdit("bundle.rules[1].building = nil", ModScriptStage::kSchema, "field building: required");
    rejectEdit("bundle.rules[1].class = nil", ModScriptStage::kSchema, "field class: required");
    rejectEdit("bundle.rules[1].building = 'library'", ModScriptStage::kSchema, "field building: unsupported value; " + buildings);
    rejectEdit("bundle.rules[1].building = 'barracks'", ModScriptStage::kSchema, "field building: unsupported value; " + buildings);
    rejectEdit("bundle.rules[1].building = 'Harbor'", ModScriptStage::kSchema, "field building: unsupported value; " + buildings);
    rejectEdit("bundle.rules[1].building = {'harbor'}", ModScriptStage::kSchema, "field building: expected string, got table");
    rejectEdit("bundle.rules[1].class = 'land'", ModScriptStage::kSchema, "field class: unsupported value; " + classes);
    rejectEdit("bundle.rules[1].class = {'ship'}", ModScriptStage::kSchema, "field class: expected string, got table");
    rejectEdit("bundle.rules[1].units = {'tank'}", ModScriptStage::kSchema, "field units: unknown field");
    rejectEdit("bundle.rules[1].kind = 'building_rank'", ModScriptStage::kSupport, "field kind: unsupported kind building_rank");
    rejectEdit("bundle.rules[1].class = 'plane'", ModScriptStage::kPublish, "conflicting rule identity");
    const auto plane = publishSource("return { provider_id='test.veteran-plane', rules = { { id='harbor-plane', kind='building_veteran', building='harbor', class='plane' } } }");
    UNSCOPED_INFO("a plane rule from another provider coexists with the ship rule: " << plane.message);
    REQUIRE((plane.published && building_veteran::RuleCount() == 2));
    const auto both = building_veteran::EffectiveMasks();
    REQUIRE((both.ship == 0x2000 && both.plane == 0x2000 && building_veteran::VeteranRank(both, 25, 0x2000, 1) == 2));
    const std::vector<std::string> undeclared{ "terrain_yield" };
    const auto                     missing = host->Publish({ "package", "main.lua", "rerevved.rules", 1, undeclared, decode(source) });
    UNSCOPED_INFO("veteran kind must be declared");
    REQUIRE((!missing.published && missing.stage == ModScriptStage::kSchema && building_veteran::RuleCount() == 2));
}

void TestHostAllocation()
{
    for (size_t package : { 0u, 1u, 4u })
    {
        reset();
        UNSCOPED_INFO("allocation earlier package");
        REQUIRE(run(5, scripts[5]).published);
        const auto before    = snapshot();
        const auto value     = decode(scripts[package]);
        bool       succeeded = false;
        for (int64_t allocation = 0; allocation < 1000; ++allocation)
        {
            const auto result = [&]
            {
                allocation::ScopedCountdown failAt(allocation);
                return publish(value, package);
            }();
            if (result.published)
            {
                succeeded = true;
                break;
            }
            UNSCOPED_INFO("host allocation failure stage");
            REQUIRE(result.stage == ModScriptStage::kPublish);
            UNSCOPED_INFO("allocation failure after partial or complete commit");
            REQUIRE(snapshot() == before);
        }
        UNSCOPED_INFO("host allocation sweep never succeeded");
        REQUIRE(succeeded);
        const auto after = snapshot();
        UNSCOPED_INFO("successful host allocation sweep did not publish");
        REQUIRE(after != before);
        UNSCOPED_INFO("earlier rules survive host allocation sweep");
        REQUIRE((run(5, scripts[5]).published && snapshot() == after));
    }
}

void TestAtomicity()
{
    reset();
    UNSCOPED_INFO("earlier Hills bundle");
    REQUIRE(run(0, scripts[0]).published);
    const auto earlier = snapshot();
    for (size_t package : { 1u, 4u })
    {
        rejected(package, "bundle.rules[3].text = 1", ModScriptStage::kSchema, "rules[3]");
        rejected(package, "bundle.rules[2].identity = 'invalid'", ModScriptStage::kSchema, "rules[2]");
        rejected(package, "bundle.rules[4] = {}; for k,v in pairs(bundle.rules[3]) do bundle.rules[4][k] = v end; bundle.rules[4].text = 'conflict'", ModScriptStage::kPublish, "native result -12");
        UNSCOPED_INFO("later invalid/conflicting bundle retained earlier rules");
        REQUIRE(snapshot() == earlier);
        bool reachedSuccess = false;
        for (int64_t checkpoint = 0; checkpoint < 200; ++checkpoint)
        {
            const auto result = [&]
            {
                const tests::ScopedPreparationFailure failAt(checkpoint);
                return run(package, scripts[package]);
            }();
            if (result.published)
            {
                reachedSuccess = true;
                break;
            }
            UNSCOPED_INFO("allocation failure publication diagnostic");
            REQUIRE((result.stage == ModScriptStage::kPublish && result.message.find("native result -13") != std::string::npos));
            UNSCOPED_INFO("allocation failure partially published");
            REQUIRE(snapshot() == earlier);
        }
        UNSCOPED_INFO("all allocation preparation checkpoints exercised");
        REQUIRE(reachedSuccess);
        const auto accepted = snapshot();
        rejected(package, "bundle.rules[3].text = 'conflicting replay'", ModScriptStage::kPublish, "rules[3]");
        UNSCOPED_INFO("conflicting replay preserved accepted bundle");
        REQUIRE(snapshot() == accepted);
        reset();
        UNSCOPED_INFO("restore earlier bundle");
        REQUIRE(run(0, scripts[0]).published);
    }
    UNSCOPED_INFO("valid later package survives earlier failures");
    REQUIRE(run(5, scripts[5]).published);
}

} // namespace

TEST_CASE("mod_script_rules", "[ctest][mod-script-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    TestScripts();
    TestEdits();
    TestSchema();
    TestOwnedValues();
    TestParameterizedKinds();
    TestEffectRequests();
    TestBuildingEffectPublication();
    TestWonderEffectPublication();
    TestCityFoundingUnit();
    TestNavalCityAttack();
    TestShoreShipAttack();
    TestUnitStealth();
    TestNavalAirRank();
    TestNavalAirUpgrade();
    TestUnitBody();
    TestCrossbowArcherUnit();
    TestEraUnitAbility();
    TestBuildingVeteran();
    TestHostAllocation();
    TestAtomicity();
}

TEST_CASE("mod_script_loadout_replaces_all_owned_domains", "[ctest][mod-script-rules]")
{
    const tests::ScopedRegistryReset registryScope;
    auto                             replacementHost = CreateModScriptRulesHost();
    auto                             native          = packageFixture(0);
    auto&                            nativeRule      = std::get<TerrainYieldRule>(native.rules.front().request);
    std::memset(nativeRule.providerId, 0, sizeof(nativeRule.providerId));
    std::memcpy(nativeRule.providerId, "native.provider", sizeof("native.provider"));
    REQUIRE(PublishRulesBundle(native).published);
    const auto                  nativeSnapshot = snapshot();
    std::vector<ModScriptValue> values;
    values.reserve(9);
    for (const auto source : scripts)
        values.push_back(decode(source));
    values.push_back(decode("return {provider_id='test.founding', rules={{id='militia', kind='city_founding_unit', unit='militia', upgrades={'loyalty'}}}}"));
    std::vector<rex::system::ModScriptPublishRequest> requests;
    for (size_t i = 0; i < scripts.size(); ++i)
        requests.push_back({ "package", "main.lua", "rerevved.rules", 1, domains[i], values[i] });
    const std::vector<std::string> foundingDomain{ "city_founding_unit" };
    requests.push_back({ "founding", "main.lua", "rerevved.rules", 1, foundingDomain, values.back() });
    ModScriptPublishResult result;
    auto                   prepared = replacementHost->PrepareReplacement(requests, result);
    REQUIRE(prepared);
    prepared->Commit();
    const auto accepted = snapshot();
    REQUIRE(accepted != nativeSnapshot);
    REQUIRE(city_founding_unit::IsEnabled());
    prepared = replacementHost->PrepareReplacement(requests, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE(snapshot() == accepted);
    values[1] = decode(mutate(1, "bundle.rules[1].percentage_delta=25; bundle.rules[2].percentage_delta=25"));
    prepared  = replacementHost->PrepareReplacement(requests, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE(snapshot() != accepted);
    prepared = replacementHost->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE(snapshot() == nativeSnapshot);
    REQUIRE_FALSE(city_founding_unit::IsEnabled());
    REQUIRE(building_effect_rules::RuleCount() == 0);
    REQUIRE(wonder_effect_rules::RuleCount() == 0);
    prepared = replacementHost->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE(snapshot() == nativeSnapshot);
}

TEST_CASE("mod_script_naval_city_attack_follows_loadout_and_suspension", "[ctest][mod-script-rules]")
{
    const tests::ScopedRegistryReset           registryScope;
    auto                                       replacementHost = CreateModScriptRulesHost();
    const auto                                 value           = decode("return { provider_id='test.naval', rules = { { id='naval-attack', kind='naval_city_attack' } } }");
    const std::vector<std::string>             domain{ "naval_city_attack" };
    const rex::system::ModScriptPublishRequest request{ "naval", "main.lua", "rerevved.rules", 1, domain, value };
    ModScriptPublishResult                     result;
    auto                                       prepared = replacementHost->PrepareReplacement(std::span(&request, 1), result);
    REQUIRE(prepared);
    REQUIRE_FALSE(naval_city_attack::IsEnabled());
    prepared->Commit();
    REQUIRE(naval_city_attack::IsEnabled());
    // Standard Rules withdraws the rule, so the game is native, and the held rule returns afterward.
    SuspendModRulesForGame(true);
    REQUIRE_FALSE(naval_city_attack::IsEnabled());
    REQUIRE(naval_city_attack::RuleCount() == 0);
    SuspendModRulesForGame(false);
    REQUIRE(naval_city_attack::IsEnabled());
    REQUIRE(naval_city_attack::RuleCount() == 1);
    prepared = replacementHost->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE_FALSE(naval_city_attack::IsEnabled());
    REQUIRE(naval_city_attack::RuleCount() == 0);
}

TEST_CASE("mod_script_shore_ship_attack_follows_loadout_and_suspension", "[ctest][mod-script-rules]")
{
    const tests::ScopedRegistryReset           registryScope;
    auto                                       replacementHost = CreateModScriptRulesHost();
    const auto                                 value           = decode("return { provider_id='test.shore', rules = { { id='shore-attack', kind='shore_ship_attack', units={'archer'} } } }");
    const std::vector<std::string>             domain{ "shore_ship_attack" };
    const rex::system::ModScriptPublishRequest request{ "shore", "main.lua", "rerevved.rules", 1, domain, value };
    ModScriptPublishResult                     result;
    auto                                       prepared = replacementHost->PrepareReplacement(std::span(&request, 1), result);
    REQUIRE(prepared);
    REQUIRE_FALSE(shore_ship_attack::IsEnabled());
    prepared->Commit();
    REQUIRE(shore_ship_attack::EffectiveUnitMask() == (1u << 9));
    // Standard Rules withdraws the rule, so the game is native, and the held rule returns afterward.
    SuspendModRulesForGame(true);
    REQUIRE_FALSE(shore_ship_attack::IsEnabled());
    REQUIRE(shore_ship_attack::RuleCount() == 0);
    SuspendModRulesForGame(false);
    REQUIRE(shore_ship_attack::EffectiveUnitMask() == (1u << 9));
    REQUIRE(shore_ship_attack::RuleCount() == 1);
    prepared = replacementHost->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE_FALSE(shore_ship_attack::IsEnabled());
    REQUIRE(shore_ship_attack::RuleCount() == 0);
}

TEST_CASE("mod_script_unit_stealth_follows_loadout_and_suspension", "[ctest][mod-script-rules]")
{
    const tests::ScopedRegistryReset           registryScope;
    auto                                       replacementHost = CreateModScriptRulesHost();
    const auto                                 value           = decode("return { provider_id='test.stealth', rules = { { id='submarine-stealth', kind='unit_stealth', units={'submarine'}, detectors={}, movement=1 } } }");
    const std::vector<std::string>             domain{ "unit_stealth" };
    const rex::system::ModScriptPublishRequest request{ "stealth", "main.lua", "rerevved.rules", 1, domain, value };
    ModScriptPublishResult                     result;
    auto                                       prepared = replacementHost->PrepareReplacement(std::span(&request, 1), result);
    REQUIRE(prepared);
    REQUIRE_FALSE(unit_stealth::IsEnabled());
    prepared->Commit();
    REQUIRE(unit_stealth::EffectiveUnitMask() == (1u << 19));
    REQUIRE(unit_stealth::MovementBonus(19) == 1);
    // Standard Rules withdraws the rule, so the game is native, and the held rule returns afterward.
    SuspendModRulesForGame(true);
    REQUIRE_FALSE(unit_stealth::IsEnabled());
    REQUIRE(unit_stealth::RuleCount() == 0);
    REQUIRE(unit_stealth::MovementBonus(19) == 0);
    SuspendModRulesForGame(false);
    REQUIRE(unit_stealth::EffectiveUnitMask() == (1u << 19));
    REQUIRE(unit_stealth::RuleCount() == 1);
    prepared = replacementHost->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE_FALSE(unit_stealth::IsEnabled());
    REQUIRE(unit_stealth::RuleCount() == 0);
}

TEST_CASE("mod_script_naval_air_rank_follows_loadout_and_suspension", "[ctest][mod-script-rules]")
{
    const tests::ScopedRegistryReset           registryScope;
    auto                                       replacementHost = CreateModScriptRulesHost();
    const auto                                 value           = decode("return { provider_id='test.rank', rules = { { id='rank-gain', kind='naval_air_rank' } } }");
    const std::vector<std::string>             domain{ "naval_air_rank" };
    const rex::system::ModScriptPublishRequest request{ "naval", "main.lua", "rerevved.rules", 1, domain, value };
    ModScriptPublishResult                     result;
    auto                                       prepared = replacementHost->PrepareReplacement(std::span(&request, 1), result);
    REQUIRE(prepared);
    REQUIRE_FALSE(naval_air_rank::IsEnabled());
    prepared->Commit();
    REQUIRE(naval_air_rank::IsEnabled());
    // Standard Rules withdraws the rule, so the game is native, and the held rule returns afterward.
    SuspendModRulesForGame(true);
    REQUIRE_FALSE(naval_air_rank::IsEnabled());
    REQUIRE(naval_air_rank::RuleCount() == 0);
    SuspendModRulesForGame(false);
    REQUIRE(naval_air_rank::IsEnabled());
    REQUIRE(naval_air_rank::RuleCount() == 1);
    prepared = replacementHost->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE_FALSE(naval_air_rank::IsEnabled());
    REQUIRE(naval_air_rank::RuleCount() == 0);
}

TEST_CASE("mod_script_naval_air_upgrade_follows_loadout_and_suspension", "[ctest][mod-script-rules]")
{
    const tests::ScopedRegistryReset           registryScope;
    auto                                       replacementHost = CreateModScriptRulesHost();
    const auto                                 upgrade         = decode("return { provider_id='test.upgrade', rules = { { id='ship-move', kind='naval_air_upgrade', class='ship', slot=2, name='Tailwind', moniker='Tailwind', "
                                                                        "description='One more tile.', icon='march', effect='movement', amount=1 } } }");
    const auto                                 rank            = decode("return { provider_id='test.rank', rules = { { id='rank-gain', kind='naval_air_rank' } } }");
    const std::vector<std::string>             upgradeDomain{ "naval_air_upgrade" };
    const std::vector<std::string>             rankDomain{ "naval_air_rank" };
    const rex::system::ModScriptPublishRequest requests[] = {
        { "upgrade", "main.lua", "rerevved.rules", 1, upgradeDomain, upgrade },
        { "rank", "main.lua", "rerevved.rules", 1, rankDomain, rank },
    };
    ModScriptPublishResult result;
    auto                   prepared = replacementHost->PrepareReplacement(std::span(requests), result);
    REQUIRE(prepared);
    REQUIRE(naval_air_upgrade::Current() == nullptr);
    prepared->Commit();
    REQUIRE(naval_air_upgrade::RuleCount() == 1);
    REQUIRE(naval_air_upgrade::Active() != nullptr);
    // Standard Rules withdraws the rules, so the game is native, and the held rules return afterward.
    SuspendModRulesForGame(true);
    REQUIRE(naval_air_upgrade::Current() == nullptr);
    REQUIRE(naval_air_upgrade::Active() == nullptr);
    REQUIRE(naval_air_upgrade::RuleCount() == 0);
    SuspendModRulesForGame(false);
    REQUIRE(naval_air_upgrade::RuleCount() == 1);
    REQUIRE(naval_air_upgrade::Active() != nullptr);
    // Without the rank rule the upgrades are published but inert.
    prepared = replacementHost->PrepareReplacement(std::span(requests, 1), result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE(naval_air_upgrade::Current() != nullptr);
    REQUIRE(naval_air_upgrade::Active() == nullptr);
    prepared = replacementHost->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE(naval_air_upgrade::Current() == nullptr);
    REQUIRE(naval_air_upgrade::RuleCount() == 0);
}

TEST_CASE("mod_script_building_veteran_follows_loadout_and_suspension", "[ctest][mod-script-rules]")
{
    const tests::ScopedRegistryReset           registryScope;
    auto                                       replacementHost = CreateModScriptRulesHost();
    const auto                                 value           = decode("return { provider_id='test.veteran', rules = { { id='harbor-veteran', kind='building_veteran', building='harbor', class='ship' } } }");
    const std::vector<std::string>             domain{ "building_veteran" };
    const rex::system::ModScriptPublishRequest request{ "veteran", "main.lua", "rerevved.rules", 1, domain, value };
    ModScriptPublishResult                     result;
    auto                                       prepared = replacementHost->PrepareReplacement(std::span(&request, 1), result);
    REQUIRE(prepared);
    REQUIRE_FALSE(building_veteran::IsEnabled());
    prepared->Commit();
    REQUIRE(building_veteran::EffectiveMasks().ship == 0x2000);
    // Standard Rules withdraws the rule, so the game is native, and the held rule returns afterward.
    SuspendModRulesForGame(true);
    REQUIRE_FALSE(building_veteran::IsEnabled());
    REQUIRE(building_veteran::RuleCount() == 0);
    SuspendModRulesForGame(false);
    REQUIRE(building_veteran::EffectiveMasks().ship == 0x2000);
    REQUIRE(building_veteran::RuleCount() == 1);
    prepared = replacementHost->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    REQUIRE_FALSE(building_veteran::IsEnabled());
    REQUIRE(building_veteran::RuleCount() == 0);
}

TEST_CASE("mod_script_replacement_cancels_and_rejects_across_domains", "[ctest][mod-script-rules]")
{
    const tests::ScopedRegistryReset registryScope;
    auto                             replacementHost = CreateModScriptRulesHost();
    // A real native registration owns this exact terrain identity.
    REQUIRE(PublishRulesBundle(packageFixture(0)).published);
    const auto                                 nativeSnapshot = snapshot();
    const auto                                 initial        = decode(scripts[1]); // Combat and nation-select text.
    const rex::system::ModScriptPublishRequest initialRequest{ "combat", "main.lua", "rerevved.rules", 1, domains[1], initial };
    ModScriptPublishResult                     result;
    auto                                       prepared = replacementHost->PrepareReplacement(std::span(&initialRequest, 1), result);
    REQUIRE(prepared);
    prepared->Commit();
    const auto accepted = snapshot();
    // Cancelling a prepared unload must retain ownership as well as values.
    prepared = replacementHost->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared.reset();
    REQUIRE(snapshot() == accepted);
    const auto                                 collision = decode(scripts[0]);
    const rex::system::ModScriptPublishRequest conflicting{ "terrain", "main.lua", "rerevved.rules", 1, domains[0], collision };
    REQUIRE_FALSE(replacementHost->PrepareReplacement(std::span(&conflicting, 1), result));
    REQUIRE(snapshot() == accepted);
    const auto                                                invalid = decode(mutate(1, "bundle.rules[3].text = 1"));
    const std::array<rex::system::ModScriptPublishRequest, 2> invalidLoadout{ initialRequest,
                                                                              rex::system::ModScriptPublishRequest{ "invalid", "main.lua", "rerevved.rules", 1, domains[1], invalid } };
    REQUIRE_FALSE(replacementHost->PrepareReplacement(invalidLoadout, result));
    REQUIRE(result.stage == ModScriptStage::kSchema);
    REQUIRE(snapshot() == accepted);
    bool succeeded = false;
    for (int64_t step = 0; step < 100; ++step)
    {
        {
            const tests::ScopedPreparationFailure failAt(step);
            prepared = replacementHost->PrepareReplacement({}, result);
        }
        if (prepared)
        {
            succeeded = true;
            break;
        }
        REQUIRE(snapshot() == accepted);
    }
    REQUIRE(succeeded);
    prepared->Commit();
    REQUIRE(snapshot() == nativeSnapshot);
}

TEST_CASE("mod_script_suspension_withdraws_and_restores_lua_rules", "[ctest][mod-script-rules]")
{
    const tests::ScopedRegistryReset registryScope;
    auto                             replacementHost = CreateModScriptRulesHost();
    // A native registration is not Lua-owned and must survive suspension.
    auto  native     = packageFixture(0);
    auto& nativeRule = std::get<TerrainYieldRule>(native.rules.front().request);
    std::memset(nativeRule.providerId, 0, sizeof(nativeRule.providerId));
    std::memcpy(nativeRule.providerId, "native.provider", sizeof("native.provider"));
    REQUIRE(PublishRulesBundle(native).published);
    const auto nativeSnapshot = snapshot();

    const auto                                 combat = decode(scripts[1]); // Combat and nation-select text.
    const rex::system::ModScriptPublishRequest combatRequest{ "combat", "main.lua", "rerevved.rules", 1, domains[1], combat };
    const auto                                 scalar = decode(scripts[2]);
    const rex::system::ModScriptPublishRequest scalarRequest{ "scalar", "main.lua", "rerevved.rules", 1, domains[2], scalar };
    ModScriptPublishResult                     result;
    auto                                       prepared = replacementHost->PrepareReplacement(std::span(&combatRequest, 1), result);
    REQUIRE(prepared);
    prepared->Commit();
    const auto combatSnapshot = snapshot();
    REQUIRE(combatSnapshot != nativeSnapshot);

    SuspendModRulesForGame(true);
    REQUIRE(snapshot() == nativeSnapshot);
    SuspendModRulesForGame(true);
    REQUIRE(snapshot() == nativeSnapshot);
    SuspendModRulesForGame(false);
    REQUIRE(snapshot() == combatSnapshot);
    SuspendModRulesForGame(false);
    REQUIRE(snapshot() == combatSnapshot);

    SECTION("a cancelled or invalid replacement leaves the held selection")
    {
        SuspendModRulesForGame(true);
        prepared = replacementHost->PrepareReplacement(std::span(&scalarRequest, 1), result);
        REQUIRE(prepared);
        prepared.reset();
        const auto                                 invalid = decode(mutate(2, "bundle.rules[2].text = 1"));
        const rex::system::ModScriptPublishRequest invalidRequest{ "invalid", "main.lua", "rerevved.rules", 1, domains[2], invalid };
        REQUIRE_FALSE(replacementHost->PrepareReplacement(std::span(&invalidRequest, 1), result));
        REQUIRE(snapshot() == nativeSnapshot);
        SuspendModRulesForGame(false);
        REQUIRE(snapshot() == combatSnapshot);
    }

    SECTION("a replacement applied while suspended publishes when the suspension ends")
    {
        SuspendModRulesForGame(true);
        prepared = replacementHost->PrepareReplacement(std::span(&scalarRequest, 1), result);
        REQUIRE(prepared);
        prepared->Commit();
        REQUIRE(snapshot() == nativeSnapshot);
        SuspendModRulesForGame(false);
        const auto scalarSnapshot = snapshot();
        REQUIRE(scalarSnapshot != nativeSnapshot);
        REQUIRE(scalarSnapshot != combatSnapshot);
        // The restored selection is Lua-owned: a replay is idempotent and an
        // unload leaves only the native registration.
        prepared = replacementHost->PrepareReplacement(std::span(&scalarRequest, 1), result);
        REQUIRE(prepared);
        prepared->Commit();
        REQUIRE(snapshot() == scalarSnapshot);
        prepared = replacementHost->PrepareReplacement({}, result);
        REQUIRE(prepared);
        prepared->Commit();
        REQUIRE(snapshot() == nativeSnapshot);
    }

    SECTION("an empty selection applied while suspended restores nothing")
    {
        SuspendModRulesForGame(true);
        prepared = replacementHost->PrepareReplacement({}, result);
        REQUIRE(prepared);
        prepared->Commit();
        SuspendModRulesForGame(false);
        REQUIRE(snapshot() == nativeSnapshot);
    }

    SECTION("a failed restore ends the suspension with no Lua rules")
    {
        host_settings::PublishLocalModSnapshot({});
        REQUIRE(host_settings::LocalModSnapshotForSettings().complete);
        SuspendModRulesForGame(true);
        {
            const tests::ScopedPreparationFailure failAt(0);
            SuspendModRulesForGame(false);
        }
        REQUIRE(snapshot() == nativeSnapshot);
        // Network setup must not match a digest for rules that were discarded.
        REQUIRE_FALSE(host_settings::LocalModSnapshotForSettings().complete);
        host_settings::PublishLocalModSnapshot({});
        SuspendModRulesForGame(false);
        REQUIRE(snapshot() == nativeSnapshot);
        // The suspension ended, so the next apply publishes at once.
        prepared = replacementHost->PrepareReplacement(std::span(&combatRequest, 1), result);
        REQUIRE(prepared);
        prepared->Commit();
        REQUIRE(snapshot() == combatSnapshot);
    }

    SECTION("suspending with no Lua rules still defers the next apply")
    {
        prepared = replacementHost->PrepareReplacement({}, result);
        REQUIRE(prepared);
        prepared->Commit();
        REQUIRE(snapshot() == nativeSnapshot);
        SuspendModRulesForGame(true);
        prepared = replacementHost->PrepareReplacement(std::span(&combatRequest, 1), result);
        REQUIRE(prepared);
        prepared->Commit();
        REQUIRE(snapshot() == nativeSnapshot);
        SuspendModRulesForGame(false);
        REQUIRE(snapshot() == combatSnapshot);
    }

    SuspendModRulesForGame(false);
}
