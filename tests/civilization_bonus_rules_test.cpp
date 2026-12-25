#include "allocation_harness.hpp"
#include "civilization_bonus_rules.h"
#include "content_tab.h"
#include "custom_civilization_probe.h"
#include "mod_script_rules.h"
#include "preparation_failure.hpp"
#include "registry_scope.hpp"
#include "rules_fixtures.hpp"

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <climits>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/system/mod_catalog.h>

namespace
{

namespace bonus      = rerevved::civilization_bonus;
namespace probe      = rerevved::custom_civilization_probe;
namespace allocation = rerevved::tests::allocation;
using rerevved::tests::rules_fixtures::snapshot;
using rex::system::ModScriptPublishRequest;
using rex::system::ModScriptPublishResult;
using rex::system::ModScriptStage;
using rex::system::ModScriptValue;

const std::filesystem::path kCanada = std::filesystem::path(REREVVED_BUNDLED_MODS_DIR) / "canada";

const std::vector<std::string> kKinds = {
    "civilization_starting_building",
    "civilization_terrain_yield",
    "civilization_building_cost",
    "civilization_unit_scalar",
    "civilization_technology",
};

ModScriptValue shippedRules()
{
    if (!std::filesystem::is_directory(kCanada.parent_path()))
        SKIP("Assemble the bundled mods before checking Canada");
    auto result = rex::system::RunModScriptFile(kCanada, "rules.lua");
    UNSCOPED_INFO(result.error.message);
    REQUIRE(result.ok);
    return std::move(result.value);
}

ModScriptValue decode(const std::string& source)
{
    auto result = rex::system::RunModScript("main.lua", source);
    UNSCOPED_INFO(result.error.message);
    REQUIRE(result.ok);
    return std::move(result.value);
}

ModScriptPublishResult publishValue(rex::system::IModScriptHost& host, const ModScriptValue& value, const std::vector<std::string>& declared = kKinds)
{
    return host.Publish({ "canada", "rules.lua", "rerevved.rules", 1, declared, value });
}

ModScriptPublishResult publishSource(rex::system::IModScriptHost& host, const std::string& source, const std::vector<std::string>& declared = kKinds)
{
    return publishValue(host, decode(source), declared);
}

void setLoadedPackages(std::initializer_list<std::string_view> ids)
{
    // No allocation here, so the countdown reaches the call itself.
    bonus::SetLoadedPackages(std::span<const std::string_view>(ids.begin(), ids.size()));
}

bool inert(const bonus::Live& live)
{
    return live.startingBuildings.empty() && live.yields.empty() && live.costs.empty() && live.scalars.empty() && live.technologies.empty();
}

// Reference the five rules of the shipped package must reproduce.
namespace retired
{

bool active(int32_t era, int32_t unlockEra)
{
    return std::max(era, 0) >= unlockEra;
}

int32_t forestFood(int32_t era, int32_t terrain, int32_t component, int32_t food)
{
    return terrain == 3 && component == 0 && active(era, 0) ? static_cast<int32_t>(static_cast<uint32_t>(food) + 1) : food;
}

int32_t templeCost(int32_t era, int32_t building, int32_t cost)
{
    return building == 3 && active(era, 1) ? cost - cost / 2 : cost;
}

int32_t rifleAttack(int32_t era, int32_t unit, int32_t attack)
{
    return unit == 10 && active(era, 2) ? attack + 1 : attack;
}

std::vector<int32_t> technologies(int32_t era)
{
    return active(era, 3) ? std::vector<int32_t>{ 31 } : std::vector<int32_t>{};
}

} // namespace retired

std::vector<int32_t> grantedTechnologies(const bonus::Live& live, int32_t era)
{
    std::vector<int32_t> granted;
    for (const auto& entry : live.technologies)
    {
        if (bonus::EraReaches(era, entry.unlockEra))
        {
            granted.push_back(entry.target);
        }
    }
    return granted;
}

using Fields = std::vector<std::pair<std::string, std::string>>;

std::string record(const std::string& id, const std::string& kind, const Fields& fields)
{
    std::string text = "{ id = '" + id + "', kind = '" + kind + "'";
    for (const auto& [name, literal] : fields)
    {
        text += ", " + name + " = " + literal;
    }
    return text + " }";
}

std::string bundle(std::initializer_list<std::string> records, const std::string& provider = "test.bonus")
{
    std::string text = "return { provider_id = '" + provider + "', rules = {";
    for (const auto& item : records)
    {
        text += item + ",";
    }
    return text + "} }";
}

Fields with(Fields fields, const std::string& name, const std::string& literal)
{
    for (auto& field : fields)
    {
        if (field.first == name)
        {
            field.second = literal;
            return fields;
        }
    }
    fields.emplace_back(name, literal);
    return fields;
}

Fields without(Fields fields, const std::string& name)
{
    std::erase_if(fields, [&](const auto& field)
                  {
                      return field.first == name;
                  });
    return fields;
}

struct KindCase
{
    std::string kind;
    Fields      fields;
    std::string numeric;
};

const std::array<KindCase, 5>& kindCases()
{
    static const std::array<KindCase, 5> cases = { {
        { "civilization_starting_building", { { "civilization", "'canada'" }, { "building", "'market'" } }, "" },
        { "civilization_terrain_yield", { { "civilization", "'canada'" }, { "unlock_era", "'ancient'" }, { "terrain", "'plains'" }, { "component", "'production'" }, { "operation", "'add'" }, { "value", "1" } }, "value" },
        { "civilization_building_cost", { { "civilization", "'canada'" }, { "unlock_era", "'medieval'" }, { "building", "'market'" }, { "percentage_delta", "-50" } }, "percentage_delta" },
        { "civilization_unit_scalar", { { "civilization", "'canada'" }, { "unlock_era", "'industrial'" }, { "unit", "'riflemen'" }, { "property", "'defense'" }, { "operation", "'add'" }, { "value", "1" } }, "value" },
        { "civilization_technology", { { "civilization", "'canada'" }, { "unlock_era", "'modern'" }, { "technology", "'railroad'" } }, "" },
    } };
    return cases;
}

} // namespace

TEST_CASE("civilization_bonus_shipped_package_manifest", "[ctest][civilization-bonus-rules]")
{
    const auto host    = rerevved::CreateModScriptRulesHost();
    const auto catalog = rex::system::DiscoverModCatalog(std::filesystem::path(REREVVED_BUNDLED_MODS_DIR), "1.0.0", rex::system::kModPluginAbiVersion, host->contracts());
    if (!std::filesystem::is_directory(kCanada.parent_path()))
        SKIP("Assemble the bundled mods before checking Canada");
    const auto* package = catalog.Find("canada");
    REQUIRE(package);
    for (const auto& diagnostic : package->diagnostics)
    {
        UNSCOPED_INFO(diagnostic.message);
    }
    CHECK(package->diagnostics.empty());
    CHECK(package->status == rex::system::ModPackageStatus::kReady);
    CHECK(package->content_kind == "civilization");
    CHECK(package->content_definition == "civilization.toml");
    CHECK(rerevved::content_tab::IsContent(*package));
    CHECK(package->payload_kind == rex::system::ModPayloadKind::kLua);
    CHECK(package->entry == "rules.lua");
    CHECK(package->api == "rerevved.rules");
    CHECK(package->api_version == 1);
    CHECK(package->required_domains == kKinds);
}

TEST_CASE("civilization_bonus_package_ids", "[ctest][civilization-bonus-rules]")
{
    for (const char* id : { "a", "canada", "ca-na-da", "0", "9-lives", "a1-b2" })
    {
        INFO(id);
        CHECK(bonus::IsPackageId(id));
    }
    CHECK(bonus::IsPackageId(std::string(63, 'a')));
    for (const char* id : { "", "-", "-canada", "canada-", "ca--nada", "Canada", "ca_nada", "ca.nada", "ca nada", "canada\n" })
    {
        INFO(id);
        CHECK(!bonus::IsPackageId(id));
    }
    CHECK(!bonus::IsPackageId(std::string(64, 'a')));
    CHECK(!bonus::IsPackageId(std::string_view("ca\0na", 5)));
}

TEST_CASE("civilization_bonus_canada_rules_equal_the_compiled_bonuses", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host  = rerevved::CreateModScriptRulesHost();
    const auto                                 rules = shippedRules();
    REQUIRE(publishValue(*host, rules).published);
    REQUIRE(bonus::RuleCount() == 5);
    setLoadedPackages({ "canada" });
    const auto live = bonus::Current(0);
    REQUIRE(live->yields.size() == 1);
    REQUIRE(live->costs.size() == 1);
    REQUIRE(live->scalars.size() == 1);
    REQUIRE(live->technologies.size() == 1);

    UNSCOPED_INFO("the era boundary and the era before it");
    CHECK(live->TerrainYield(-1, probe::kTerrainForest, bonus::kComponentFood, 1) == 2);
    CHECK(live->TerrainYield(0, probe::kTerrainForest, bonus::kComponentFood, 1) == 2);
    CHECK(live->TerrainYield(0, probe::kTerrainForest, bonus::kComponentProduction, 1) == 1);
    CHECK(live->TerrainYield(0, probe::kTerrainPlains, bonus::kComponentFood, 1) == 1);
    CHECK(live->TerrainYield(0, probe::kTerrainPlains, bonus::kComponentProduction, 1) == 1);
    CHECK(live->TerrainYield(0, 4, bonus::kComponentFood, 1) == 1);
    CHECK(live->BuildingCost(0, probe::kBuildingTemple, 60) == 60);
    CHECK(live->BuildingCost(1, probe::kBuildingTemple, 60) == 30);
    CHECK(live->BuildingCost(3, probe::kBuildingTemple, 61) == 31);
    CHECK(live->BuildingCost(1, probe::kBuildingTemple + 1, 60) == 60);
    CHECK(live->BuildingCost(1, probe::kBuildingMarket, 60) == 60);
    CHECK(live->UnitScalar(1, probe::kUnitRiflemen, bonus::kPropertyAttack, 5) == 5);
    CHECK(live->UnitScalar(2, probe::kUnitRiflemen, bonus::kPropertyAttack, 5) == 6);
    CHECK(live->UnitScalar(4, probe::kUnitRiflemen, bonus::kPropertyAttack, 5) == 6);
    CHECK(live->UnitScalar(2, probe::kUnitRiflemen - 1, bonus::kPropertyAttack, 5) == 5);
    CHECK(live->UnitScalar(3, probe::kUnitRiflemen, bonus::kPropertyDefense, 5) == 5);
    CHECK(grantedTechnologies(*live, 2).empty());
    CHECK(grantedTechnologies(*live, 3) == std::vector<int32_t>{ probe::kTechnologyRailroad });
    CHECK(live->startingBuildings == std::vector<int32_t>{ probe::kBuildingMarket });

    UNSCOPED_INFO("every era and input equals the retired compiled decision");
    for (int32_t era = -1; era <= 4; ++era)
    {
        for (int32_t terrain = 0; terrain <= 7; ++terrain)
        {
            for (const int32_t component : { bonus::kComponentFood, bonus::kComponentProduction })
            {
                for (const int32_t amount : { -3, 0, 1, 9, INT32_MAX })
                {
                    CHECK(live->TerrainYield(era, terrain, component, amount) == retired::forestFood(era, terrain, component, amount));
                }
            }
        }
        for (const int32_t building : { 0, 2, 3, 4, 5, 103 })
        {
            for (const int32_t cost : { INT32_MIN, -61, -1, 0, 1, 2, 59, 60, 61, 1000, INT32_MAX })
            {
                CHECK(live->BuildingCost(era, building, cost) == retired::templeCost(era, building, cost));
            }
        }
        for (const int32_t unit : { 0, 9, 10, 11 })
        {
            for (const int32_t attack : { INT32_MIN, -1, 0, 5, 1000, INT32_MAX - 1 })
            {
                CHECK(live->UnitScalar(era, unit, bonus::kPropertyAttack, attack) == retired::rifleAttack(era, unit, attack));
                CHECK(live->UnitScalar(era, unit, bonus::kPropertyDefense, attack) == attack);
            }
        }
        CHECK(grantedTechnologies(*live, era) == retired::technologies(era));
    }
}

TEST_CASE("civilization_bonus_hook_path_does_not_allocate", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host = rerevved::CreateModScriptRulesHost();
    REQUIRE(publishValue(*host, shippedRules()).published);
    setLoadedPackages({ "canada" });
    int64_t       sum         = 0;
    std::uint64_t allocations = 0;
    {
        const allocation::ScopedAllocationCount count;
        const auto                              live = bonus::Current(0);
        sum += live->TerrainYield(3, probe::kTerrainForest, bonus::kComponentFood, 1);
        sum += live->BuildingCost(3, probe::kBuildingTemple, 60);
        sum += live->UnitScalar(3, probe::kUnitRiflemen, bonus::kPropertyAttack, 5);
        sum += static_cast<int64_t>(live->technologies.size() + live->startingBuildings.size());
        allocations = count.Count();
    }
    CHECK(sum == 2 + 30 + 6 + 2);
    CHECK(allocations == 0);
}

TEST_CASE("civilization_bonus_rules_are_inert_for_another_package", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host = rerevved::CreateModScriptRulesHost();

    UNSCOPED_INFO("nothing is published");
    setLoadedPackages({ "canada" });
    CHECK(inert(*bonus::Current(0)));
    CHECK(bonus::Current(0)->TerrainYield(3, probe::kTerrainForest, bonus::kComponentFood, 1) == 1);
    CHECK(bonus::Current(0)->BuildingCost(3, probe::kBuildingTemple, 60) == 60);

    UNSCOPED_INFO("the rules name a package that is not loaded");
    REQUIRE(publishValue(*host, shippedRules()).published);
    CHECK(!inert(*bonus::Current(0)));
    for (const char* other : { "", "canada2", "canad", "canada-", "Canada", "other" })
    {
        INFO(other);
        setLoadedPackages({ other });
        CHECK(bonus::RuleCount() == 5);
        const auto live = bonus::Current(0);
        CHECK(inert(*live));
        CHECK(live->TerrainYield(3, probe::kTerrainForest, bonus::kComponentFood, 1) == 1);
        CHECK(live->BuildingCost(3, probe::kBuildingTemple, 60) == 60);
        CHECK(live->UnitScalar(3, probe::kUnitRiflemen, bonus::kPropertyAttack, 5) == 5);
        CHECK(grantedTechnologies(*live, 3).empty());
    }
    setLoadedPackages({ "canada" });
    CHECK(!inert(*bonus::Current(0)));
}

TEST_CASE("civilization_bonus_rules_follow_publication_and_suspension", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host    = rerevved::CreateModScriptRulesHost();
    const auto                                 rules   = shippedRules();
    const ModScriptPublishRequest              request = { "canada", "rules.lua", "rerevved.rules", 1, kKinds, rules };
    ModScriptPublishResult                     result;

    UNSCOPED_INFO("a package loaded before its rules publish applies them at commit");
    setLoadedPackages({ "canada" });
    auto prepared = host->PrepareReplacement(std::span(&request, 1), result);
    REQUIRE(prepared);
    CHECK(inert(*bonus::Current(0)));
    prepared->Commit();
    CHECK(bonus::RuleCount() == 5);
    CHECK(!inert(*bonus::Current(0)));
    CHECK(bonus::Current(0)->TerrainYield(0, probe::kTerrainForest, bonus::kComponentFood, 1) == 2);

    UNSCOPED_INFO("a replacement that removes the rules ends their effects");
    prepared = host->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    CHECK(bonus::RuleCount() == 0);
    CHECK(inert(*bonus::Current(0)));

    UNSCOPED_INFO("a cancelled replacement changes nothing");
    prepared = host->PrepareReplacement(std::span(&request, 1), result);
    REQUIRE(prepared);
    prepared.reset();
    CHECK(inert(*bonus::Current(0)));
    prepared = host->PrepareReplacement(std::span(&request, 1), result);
    REQUIRE(prepared);
    prepared->Commit();
    CHECK(!inert(*bonus::Current(0)));

    UNSCOPED_INFO("Standard Rules suspension withdraws the bonuses and the end of it restores them");
    rerevved::SuspendModRulesForGame(true);
    CHECK(bonus::RuleCount() == 0);
    CHECK(inert(*bonus::Current(0)));
    rerevved::SuspendModRulesForGame(false);
    CHECK(bonus::RuleCount() == 5);
    CHECK(bonus::Current(0)->UnitScalar(2, probe::kUnitRiflemen, bonus::kPropertyAttack, 5) == 6);

    UNSCOPED_INFO("the loaded package can change after the rules were published");
    setLoadedPackages({ "other" });
    CHECK(inert(*bonus::Current(0)));
    setLoadedPackages({ "canada" });
    CHECK(!inert(*bonus::Current(0)));
    prepared = host->PrepareReplacement({}, result);
    REQUIRE(prepared);
    prepared->Commit();
    CHECK(bonus::RuleCount() == 0);
}

TEST_CASE("civilization_bonus_rules_compose", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host = rerevved::CreateModScriptRulesHost();
    setLoadedPackages({ "canada" });
    const auto& cases = kindCases();
    const auto  extra = [&](size_t index, const std::string& id, const std::string& name, const std::string& literal)
    {
        return record(id, cases[index].kind, with(cases[index].fields, name, literal));
    };
    const auto source = bundle({
        record("first-yield", cases[1].kind, cases[1].fields),
        extra(1, "second-yield", "value", "2"),
        extra(1, "tenth-yield", "value", "10"),
        record("first-cost", cases[2].kind, cases[2].fields),
        extra(2, "second-cost", "percentage_delta", "-20"),
        record("market-a", cases[0].kind, cases[0].fields),
        record("market-b", cases[0].kind, cases[0].fields),
        record("first-tech", cases[4].kind, cases[4].fields),
        record("second-tech", cases[4].kind, cases[4].fields),
        record("first-scalar", cases[3].kind, cases[3].fields),
        extra(3, "second-scalar", "value", "3"),
    });
    REQUIRE(publishSource(*host, source).published);
    const auto live = bonus::Current(0);
    UNSCOPED_INFO("values add");
    CHECK(live->TerrainYield(0, 2, bonus::kComponentProduction, 1) == 1 + 1 + 2 + 10);
    CHECK(live->UnitScalar(2, probe::kUnitRiflemen, bonus::kPropertyDefense, 5) == 5 + 1 + 3);
    CHECK(live->UnitScalar(1, probe::kUnitRiflemen, bonus::kPropertyDefense, 5) == 5);
    UNSCOPED_INFO("percentage deltas add");
    CHECK(live->BuildingCost(1, probe::kBuildingMarket, 100) == 30);
    UNSCOPED_INFO("each starting building is granted once and each technology listed");
    CHECK(live->startingBuildings.size() == 1);
    CHECK(grantedTechnologies(*live, 3).size() == 2);

    UNSCOPED_INFO("the total discount stops at 90 percentage points");
    REQUIRE(publishSource(*host, bundle({ extra(2, "third-cost", "percentage_delta", "-90"), extra(2, "fourth-cost", "percentage_delta", "-90") }, "test.second")).published);
    CHECK(bonus::Current(0)->BuildingCost(1, probe::kBuildingMarket, 100) == 10);
    CHECK(bonus::Current(0)->BuildingCost(1, probe::kBuildingMarket, 61) == 61 - 54);
    CHECK(bonus::Current(0)->BuildingCost(0, probe::kBuildingMarket, 100) == 100);
}

TEST_CASE("civilization_bonus_temple_and_attack_tokens", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host  = rerevved::CreateModScriptRulesHost();
    const auto&                                cases = kindCases();
    setLoadedPackages({ "canada" });

    UNSCOPED_INFO("each building and property token publishes and changes only its own target");
    const auto source = bundle({
        record("temple-start", cases[0].kind, with(cases[0].fields, "building", "'temple'")),
        record("temple-cost", cases[2].kind, with(cases[2].fields, "building", "'temple'")),
        record("market-cost", cases[2].kind, with(cases[2].fields, "percentage_delta", "-20")),
        record("attack", cases[3].kind, with(cases[3].fields, "property", "'attack'")),
        record("defense", cases[3].kind, with(with(cases[3].fields, "property", "'defense'"), "value", "3")),
    });
    REQUIRE(publishSource(*host, source).published);
    const auto live = bonus::Current(0);
    CHECK(live->startingBuildings == std::vector<int32_t>{ probe::kBuildingTemple });
    CHECK(live->BuildingCost(1, probe::kBuildingTemple, 100) == 50);
    CHECK(live->BuildingCost(1, probe::kBuildingMarket, 100) == 80);
    CHECK(live->BuildingCost(1, probe::kBuildingTemple - 1, 100) == 100);
    CHECK(live->UnitScalar(2, probe::kUnitRiflemen, bonus::kPropertyAttack, 5) == 6);
    CHECK(live->UnitScalar(2, probe::kUnitRiflemen, bonus::kPropertyDefense, 5) == 8);
    CHECK(live->UnitScalar(2, probe::kUnitRiflemen, 0, 5) == 5);
    CHECK(live->UnitScalar(2, probe::kUnitRiflemen, 3, 5) == 5);
    CHECK(live->UnitScalar(1, probe::kUnitRiflemen, bonus::kPropertyAttack, 5) == 5);

    UNSCOPED_INFO("the property words are the guest-side numbers and only attack and defense are valid payloads");
    CHECK(bonus::kPropertyDefense == 1);
    CHECK(bonus::kPropertyAttack == 2);
    CHECK(probe::kBuildingTemple == 3);
    bonus::Rule rule{};
    rule.structSize = sizeof(rule);
    std::strcpy(rule.providerId, "test.bonus");
    std::strcpy(rule.ruleId, "scalar");
    std::strcpy(rule.civilization, "canada");
    rule.kind      = bonus::Kind::UnitScalar;
    rule.unlockEra = probe::kEraIndustrial;
    rule.target    = probe::kUnitRiflemen;
    rule.operation = bonus::kOperationAdd;
    rule.value     = 1;
    bonus::Rule normalized{};
    for (const int32_t property : { 0, 1, 2, 3, -1 })
    {
        rule.attribute = property;
        CHECK((bonus::NormalizeRequest(&rule, normalized) == 0) == (property == bonus::kPropertyDefense || property == bonus::kPropertyAttack));
    }
    rule.attribute = bonus::kPropertyAttack;
    for (const int32_t value : { 0, 11, -1 })
    {
        rule.value = value;
        CHECK(bonus::NormalizeRequest(&rule, normalized) == bonus::kInvalidArgument);
    }
}

TEST_CASE("civilization_bonus_terrain_yield_takes_each_terrain_and_component", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host = rerevved::CreateModScriptRulesHost();
    setLoadedPackages({ "canada" });
    const std::array<std::pair<const char*, int32_t>, 2> terrains   = { { { "plains", probe::kTerrainPlains }, { "forest", probe::kTerrainForest } } };
    const std::array<std::pair<const char*, int32_t>, 2> components = { { { "production", bonus::kComponentProduction }, { "food", bonus::kComponentFood } } };

    UNSCOPED_INFO("each of the four combinations publishes and changes only its own tile and component");
    std::vector<std::string> records;
    for (const auto& [terrainName, terrain] : terrains)
    {
        for (const auto& [componentName, component] : components)
        {
            records.push_back(record(std::string(terrainName) + "-" + componentName, "civilization_terrain_yield", { { "civilization", "'canada'" }, { "unlock_era", "'ancient'" }, { "terrain", std::string("'") + terrainName + "'" }, { "component", std::string("'") + componentName + "'" }, { "operation", "'add'" }, { "value", std::to_string(2 * (terrain - probe::kTerrainPlains) + 2 - component) } }));
        }
    }
    std::string source = "return { provider_id = 'test.bonus', rules = {";
    for (const auto& item : records)
    {
        source += item + ",";
    }
    REQUIRE(publishSource(*host, source + "} }").published);
    const auto live = bonus::Current(0);
    for (const auto& [terrainName, terrain] : terrains)
    {
        for (const auto& [componentName, component] : components)
        {
            INFO(terrainName << " " << componentName);
            CHECK(live->TerrainYield(0, terrain, component, 100) == 100 + 2 * (terrain - probe::kTerrainPlains) + 2 - component);
        }
    }
    CHECK(live->TerrainYield(0, probe::kTerrainForest + 1, bonus::kComponentFood, 100) == 100);
}

TEST_CASE("civilization_bonus_publication_is_all_or_nothing", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host  = rerevved::CreateModScriptRulesHost();
    const auto                                 rules = shippedRules();
    setLoadedPackages({ "canada" });

    UNSCOPED_INFO("a preparation failure at any step leaves no rule and no effect");
    bool published = false;
    for (int64_t step = 0; step < 200; ++step)
    {
        ModScriptPublishResult result;
        {
            const rerevved::tests::ScopedPreparationFailure failAt(step);
            result = publishValue(*host, rules);
        }
        if (result.published)
        {
            published = true;
            break;
        }
        REQUIRE(bonus::RuleCount() == 0);
        REQUIRE(inert(*bonus::Current(0)));
    }
    REQUIRE(published);
    CHECK(bonus::RuleCount() == 5);
    CHECK(!inert(*bonus::Current(0)));

    UNSCOPED_INFO("an allocation failure while resolving leaves the whole set or none of it");
    bool resolved = false;
    for (int64_t count = 0; count < 200 && !resolved; ++count)
    {
        setLoadedPackages({ "other" });
        {
            const allocation::ScopedCountdown failAfter(count);
            setLoadedPackages({ "canada" });
        }
        const auto live  = bonus::Current(0);
        const bool whole = live->yields.size() == 1 && live->costs.size() == 1 && live->scalars.size() == 1 && live->technologies.size() == 1 && live->startingBuildings.size() == 1;
        REQUIRE((whole || inert(*live)));
        resolved = whole;
    }
    CHECK(resolved);

    UNSCOPED_INFO("a conflict in a mixed bundle publishes none of its records");
    setLoadedPackages({ "canada" });
    const auto before   = snapshot();
    const auto conflict = publishSource(*host, "return { provider_id = 'canada', rules = { { id = 'hill', kind = 'terrain_yield', terrain = 'hill', component = 'production', operation = 'add', value = 1 }, " + record("forest-food", kindCases()[1].kind, with(kindCases()[1].fields, "value", "2")) + " } }", [&]
                                        {
                                            auto declared = kKinds;
                                            declared.push_back("terrain_yield");
                                            return declared;
                                        }());
    CHECK(!conflict.published);
    CHECK(conflict.stage == ModScriptStage::kPublish);
    CHECK(conflict.message.find("conflicting rule identity") != std::string::npos);
    CHECK(snapshot() == before);
    CHECK(bonus::Current(0)->TerrainYield(0, probe::kTerrainForest, bonus::kComponentFood, 1) == 2);

    UNSCOPED_INFO("identical replay is idempotent");
    REQUIRE(publishValue(*host, rules).published);
    CHECK(snapshot() == before);
}

TEST_CASE("civilization_bonus_schema", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host  = rerevved::CreateModScriptRulesHost();
    const auto&                                cases = kindCases();

    const auto rejects = [&](const std::string& source, ModScriptStage stage, const std::string& text, const std::vector<std::string>& declared = kKinds)
    {
        const auto result = publishSource(*host, source, declared);
        INFO(source);
        INFO(result.message);
        CHECK(!result.published);
        CHECK(result.stage == stage);
        CHECK(result.message.find(text) != std::string::npos);
        CHECK(bonus::RuleCount() == 0);
    };
    const auto one = [&](size_t index, const Fields& fields)
    {
        return bundle({ record("rule", cases[index].kind, fields) });
    };

    for (size_t index = 0; index < cases.size(); ++index)
    {
        const auto& item = cases[index];
        INFO(item.kind);
        UNSCOPED_INFO("a complete record publishes");
        REQUIRE(publishSource(*host, one(index, item.fields)).published);
        REQUIRE(bonus::RuleCount() == 1);
        bonus::ResetForTests();
        rejects(one(index, item.fields), ModScriptStage::kSchema, "domain not declared in requires", { "terrain_yield" });
        for (const auto& [name, literal] : item.fields)
        {
            INFO(name);
            rejects(one(index, without(item.fields, name)), ModScriptStage::kSchema, "field " + name + ": required");
            const bool numeric = name == item.numeric;
            rejects(one(index, with(item.fields, name, numeric ? "'1'" : "1")), ModScriptStage::kSchema, "field " + name + ": expected " + (numeric ? "integer, got string" : "string, got integer"));
        }
        rejects(one(index, with(item.fields, "extra", "'x'")), ModScriptStage::kSchema, "field extra: unknown field");
    }

    UNSCOPED_INFO("fields of another kind are unknown");
    rejects(one(0, with(cases[0].fields, "unlock_era", "'ancient'")), ModScriptStage::kSchema, "field unlock_era: unknown field");
    rejects(one(1, with(cases[1].fields, "building", "'market'")), ModScriptStage::kSchema, "field building: unknown field");
    rejects(one(2, with(cases[2].fields, "value", "1")), ModScriptStage::kSchema, "field value: unknown field");
    rejects(one(4, with(cases[4].fields, "value", "1")), ModScriptStage::kSchema, "field value: unknown field");

    UNSCOPED_INFO("a civilization is a package ID");
    const std::string civilizationText = "field civilization: expected a civilization package ID";
    for (const std::string& id : std::vector<std::string>{ "Canada", "-canada", "canada-", "ca--nada", "", std::string(64, 'a'), "ca_nada", "ca.nada", "ca nada" })
    {
        INFO(id);
        for (size_t index = 0; index < cases.size(); ++index)
        {
            rejects(one(index, with(cases[index].fields, "civilization", "'" + id + "'")), ModScriptStage::kSchema, civilizationText);
        }
    }
    for (const std::string& id : std::vector<std::string>{ "a", "ca-na-da", "0", std::string(63, 'a') })
    {
        INFO(id);
        REQUIRE(publishSource(*host, one(4, with(cases[4].fields, "civilization", "'" + id + "'"))).published);
        bonus::ResetForTests();
    }

    UNSCOPED_INFO("unsupported tokens report the supported set");
    const std::string eras = "supported values: ancient, medieval, industrial, modern";
    rejects(one(1, with(cases[1].fields, "unlock_era", "'classical'")), ModScriptStage::kSchema, "field unlock_era: unsupported value; " + eras);
    rejects(one(2, with(cases[2].fields, "unlock_era", "'Ancient'")), ModScriptStage::kSchema, eras);
    rejects(one(3, with(cases[3].fields, "unlock_era", "'future'")), ModScriptStage::kSchema, eras);
    rejects(one(4, with(cases[4].fields, "unlock_era", "'future'")), ModScriptStage::kSchema, eras);
    rejects(one(0, with(cases[0].fields, "building", "'library'")), ModScriptStage::kSchema, "field building: unsupported value; supported values: temple, market");
    rejects(one(2, with(cases[2].fields, "building", "'library'")), ModScriptStage::kSchema, "field building: unsupported value; supported values: temple, market");
    rejects(one(1, with(cases[1].fields, "terrain", "'hill'")), ModScriptStage::kSchema, "field terrain: unsupported value; supported values: plains, forest");
    rejects(one(1, with(cases[1].fields, "component", "'trade'")), ModScriptStage::kSchema, "field component: unsupported value; supported values: production, food");
    rejects(one(1, with(cases[1].fields, "operation", "'replace'")), ModScriptStage::kSchema, "field operation: unsupported value; supported values: add");
    rejects(one(3, with(cases[3].fields, "unit", "'warrior'")), ModScriptStage::kSchema, "field unit: unsupported value; supported values: riflemen");
    rejects(one(3, with(cases[3].fields, "property", "'movement'")), ModScriptStage::kSchema, "field property: unsupported value; supported values: defense, attack");
    rejects(one(3, with(cases[3].fields, "operation", "'multiply'")), ModScriptStage::kSchema, "field operation: unsupported value; supported values: add");
    rejects(one(4, with(cases[4].fields, "technology", "'writing'")), ModScriptStage::kSchema, "field technology: unsupported value; supported values: railroad");

    UNSCOPED_INFO("numbers are whole and within their range");
    for (const size_t index : { size_t{ 1 }, size_t{ 3 } })
    {
        for (const char* ok : { "1", "10", "2.0" })
        {
            REQUIRE(publishSource(*host, one(index, with(cases[index].fields, "value", ok))).published);
            bonus::ResetForTests();
        }
        for (const char* bad : { "0", "11", "-1", "1.5", "2147483648" })
        {
            INFO(bad);
            rejects(one(index, with(cases[index].fields, "value", bad)), ModScriptStage::kSchema, "field value:");
        }
        rejects(one(index, with(cases[index].fields, "value", "0")), ModScriptStage::kSchema, "field value: expected integer from 1 to 10");
    }
    for (const char* ok : { "-1", "-90", "-50" })
    {
        REQUIRE(publishSource(*host, one(2, with(cases[2].fields, "percentage_delta", ok))).published);
        bonus::ResetForTests();
    }
    for (const char* bad : { "0", "1", "-91", "50", "-0.5" })
    {
        INFO(bad);
        rejects(one(2, with(cases[2].fields, "percentage_delta", bad)), ModScriptStage::kSchema, "field percentage_delta:");
    }
    rejects(one(2, with(cases[2].fields, "percentage_delta", "-91")), ModScriptStage::kSchema, "field percentage_delta: expected integer from -90 to -1");

    UNSCOPED_INFO("the same identity with a changed record conflicts");
    REQUIRE(publishSource(*host, one(1, cases[1].fields)).published);
    const auto changed = publishSource(*host, one(1, with(cases[1].fields, "value", "2")));
    CHECK(!changed.published);
    CHECK(changed.stage == ModScriptStage::kPublish);
    CHECK(changed.message.find("conflicting rule identity") != std::string::npos);
    CHECK(bonus::RuleCount() == 1);
    CHECK(publishSource(*host, one(1, cases[1].fields)).published);
    CHECK(bonus::RuleCount() == 1);
}

TEST_CASE("civilization_bonus_rules_resolve_into_their_own_slots", "[ctest][civilization-bonus-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 host     = rerevved::CreateModScriptRulesHost();
    const auto&                                cases    = kindCases();
    const auto                                 forOther = [&](size_t index, const std::string& id, const std::string& name, const std::string& literal)
    {
        return record(id, cases[index].kind, with(with(cases[index].fields, "civilization", "'other'"), name, literal));
    };
    const auto source = bundle({
        record("canada-yield", cases[1].kind, cases[1].fields),
        record("canada-tech", cases[4].kind, cases[4].fields),
        forOther(1, "other-yield", "value", "3"),
        forOther(0, "other-market", "building", "'market'"),
        forOther(3, "other-scalar", "value", "2"),
    });
    const auto check  = [&](size_t canadaSlot, size_t otherSlot)
    {
        INFO("canada " << canadaSlot << " other " << otherSlot);
        const auto canada = bonus::Current(canadaSlot);
        const auto other  = bonus::Current(otherSlot);
        CHECK(canada->TerrainYield(0, 2, bonus::kComponentProduction, 1) == 2);
        CHECK(canada->technologies.size() == 1);
        CHECK(canada->startingBuildings.empty());
        CHECK(canada->scalars.empty());
        CHECK(other->TerrainYield(0, 2, bonus::kComponentProduction, 1) == 4);
        CHECK(other->technologies.empty());
        CHECK(other->startingBuildings == std::vector<int32_t>{ probe::kBuildingMarket });
        CHECK(other->UnitScalar(2, probe::kUnitRiflemen, bonus::kPropertyDefense, 5) == 7);
        CHECK(canada->UnitScalar(2, probe::kUnitRiflemen, bonus::kPropertyDefense, 5) == 5);
    };

    UNSCOPED_INFO("loaded before the rules publish");
    setLoadedPackages({ "canada", "other" });
    REQUIRE(publishSource(*host, source).published);
    check(0, 1);
    CHECK(inert(*bonus::Current(2)));

    UNSCOPED_INFO("the slot follows the load order");
    setLoadedPackages({ "other", "canada" });
    check(1, 0);
    setLoadedPackages({ "unrelated", "other", "canada" });
    check(2, 1);
    CHECK(inert(*bonus::Current(0)));

    UNSCOPED_INFO("an unloaded slot is empty and no slot leaks into it");
    setLoadedPackages({ "canada" });
    CHECK(!inert(*bonus::Current(0)));
    CHECK(inert(*bonus::Current(1)));
    CHECK(inert(*bonus::Current(2)));
    CHECK(bonus::Current(1)->TerrainYield(0, 2, bonus::kComponentProduction, 1) == 1);
    setLoadedPackages({});
    for (size_t slot = 0; slot < 3; ++slot)
    {
        CHECK(inert(*bonus::Current(slot)));
    }
    CHECK(bonus::RuleCount() == 5);

    UNSCOPED_INFO("slots past the third do not exist");
    setLoadedPackages({ "canada", "other", "unrelated", "canada" });
    check(0, 1);
    for (const size_t slot : { size_t{ 3 }, size_t{ 4 }, size_t{ 1000 } })
    {
        const auto live = bonus::Current(slot);
        REQUIRE(live);
        CHECK(inert(*live));
    }

    UNSCOPED_INFO("loaded packages resolve rules published afterwards");
    bonus::ResetForTests();
    setLoadedPackages({ "other", "canada" });
    CHECK(inert(*bonus::Current(0)));
    CHECK(inert(*bonus::Current(1)));
    REQUIRE(publishSource(*host, source).published);
    check(1, 0);
}
