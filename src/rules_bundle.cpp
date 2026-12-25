#include "rules_bundle.h"
#include "building_effect_rules_registry.h"
#include "custom_civilization_probe.h"
#include "nation_select_text_registry.h"
#include "terrain_yield_rules_registry.h"
#include "unique_era_abilities_registry.h"
#include "unique_unit_rules_registry.h"
#include "unit_combat_rules_registry.h"
#include "unit_effect_rules_registry.h"
#include "unit_movement_rules_registry.h"
#include "unit_production_cost_rules_registry.h"
#include "wonder_effect_rules_registry.h"
#include <algorithm>
#include <cstring>
#include <iterator>
#include <new>
#include <span>
#include <tuple>
#include <type_traits>

namespace rerevved::rules_bundle
{
namespace
{

#ifdef RULES_BUNDLE_TESTING
thread_local int64_t preparationSteps = -1;
#endif
void preparationCheckpoint()
{
#ifdef RULES_BUNDLE_TESTING
    if (preparationSteps == 0)
    {
        throw std::bad_alloc();
    }
    if (preparationSteps > 0)
    {
        --preparationSteps;
    }
#endif
}

template <typename T>
struct Registry;

template <>
struct Registry<TerrainYieldRule>
{
    static constexpr Domain  domain        = Domain::TerrainYieldRule;
    static constexpr int32_t internalError = TERRAIN_YIELD_RULES_ERR_INTERNAL;
    static constexpr auto    normalize     = terrain_yield_rules::NormalizeRequest;
    static constexpr auto    lock          = terrain_yield_rules::AcquirePublicationLock;
    static constexpr auto    build         = terrain_yield_rules::BuildCandidate;
    static constexpr auto    commit        = terrain_yield_rules::CommitCandidate;
};

template <>
struct Registry<UnitCombatRule>
{
    static constexpr Domain  domain        = Domain::UnitCombatRule;
    static constexpr int32_t internalError = UNIT_COMBAT_RULES_ERR_INTERNAL;
    static constexpr auto    normalize     = unit_combat_rules::NormalizeRequest;
    static constexpr auto    lock          = unit_combat_rules::AcquirePublicationLock;
    static constexpr auto    build         = unit_combat_rules::BuildCandidate;
    static constexpr auto    commit        = unit_combat_rules::CommitCandidate;
};

template <>
struct Registry<UniqueUnitScalarRule>
{
    static constexpr Domain  domain        = Domain::UniqueUnitScalarRule;
    static constexpr int32_t internalError = UNIQUE_UNIT_RULES_ERR_INTERNAL;
    static constexpr auto    normalize     = unique_unit_rules::NormalizeRequest;
    static constexpr auto    lock          = unique_unit_rules::AcquirePublicationLock;
    static constexpr auto    build         = unique_unit_rules::BuildCandidate;
    static constexpr auto    commit        = unique_unit_rules::CommitCandidate;
};

template <>
struct Registry<UnitMovementRule>
{
    static constexpr Domain  domain        = Domain::UnitMovementRule;
    static constexpr int32_t internalError = UNIT_MOVEMENT_RULES_ERR_INTERNAL;
    static constexpr auto    normalize     = unit_movement_rules::NormalizeRequest;
    static constexpr auto    lock          = unit_movement_rules::AcquirePublicationLock;
    static constexpr auto    build         = unit_movement_rules::BuildCandidate;
    static constexpr auto    commit        = unit_movement_rules::CommitCandidate;
};

template <>
struct Registry<UnitEffectRule>
{
    static constexpr Domain  domain        = Domain::UnitEffectRule;
    static constexpr int32_t internalError = UNIT_EFFECT_RULES_ERR_INTERNAL;
    static constexpr auto    normalize     = unit_effect_rules::NormalizeRequest;
    static constexpr auto    lock          = unit_effect_rules::AcquirePublicationLock;
    static constexpr auto    build         = unit_effect_rules::BuildCandidate;
    static constexpr auto    commit        = unit_effect_rules::CommitCandidate;
};

template <>
struct Registry<UnitProductionCostRule>
{
    static constexpr Domain  domain        = Domain::UnitProductionCostRule;
    static constexpr int32_t internalError = UNIT_PRODUCTION_COST_RULES_ERR_INTERNAL;
    static constexpr auto    normalize     = unit_production_cost_rules::NormalizeRequest;
    static constexpr auto    lock          = unit_production_cost_rules::AcquirePublicationLock;
    static constexpr auto    build         = unit_production_cost_rules::BuildCandidate;
    static constexpr auto    commit        = unit_production_cost_rules::CommitCandidate;
};

template <>
struct Registry<EraAbilityReplacement>
{
    static constexpr Domain  domain        = Domain::EraAbilityReplacement;
    static constexpr int32_t internalError = ERA_ABILITIES_ERR_INTERNAL;
    static constexpr auto    normalize     = unique_era_abilities::NormalizeRequest;
    static constexpr auto    lock          = unique_era_abilities::AcquirePublicationLock;
    static constexpr auto    build         = unique_era_abilities::BuildCandidate;
    static constexpr auto    commit        = unique_era_abilities::CommitCandidate;
};

template <>
struct Registry<NationSelectTextRule>
{
    static constexpr Domain  domain        = Domain::NationSelectTextRule;
    static constexpr int32_t internalError = NATION_SELECT_TEXT_ERR_INTERNAL;
    static constexpr auto    normalize     = nation_select_text::NormalizeRequest;
    static constexpr auto    lock          = nation_select_text::AcquirePublicationLock;
    static constexpr auto    build         = nation_select_text::BuildCandidate;
    static constexpr auto    commit        = nation_select_text::CommitCandidate;
};

template <>
struct Registry<BuildingEffectRuleV2>
{
    static constexpr Domain  domain        = Domain::BuildingEffectRule;
    static constexpr int32_t internalError = BUILDING_EFFECT_RULES_ERR_INTERNAL;
    static constexpr auto    normalize     = building_effect_rules::NormalizeRequest;
    static constexpr auto    lock          = building_effect_rules::AcquirePublicationLock;
    static constexpr auto    build         = building_effect_rules::BuildCandidate;
    static constexpr auto    commit        = building_effect_rules::CommitCandidate;
};

template <>
struct Registry<WonderEffectRuleV2>
{
    static constexpr Domain  domain        = Domain::WonderEffectRule;
    static constexpr int32_t internalError = WONDER_EFFECT_RULES_ERR_INTERNAL;
    static constexpr auto    normalize     = wonder_effect_rules::NormalizeRequest;
    static constexpr auto    lock          = wonder_effect_rules::AcquirePublicationLock;
    static constexpr auto    build         = wonder_effect_rules::BuildCandidate;
    static constexpr auto    commit        = wonder_effect_rules::CommitCandidate;
};

template <>
struct Registry<city_founding_unit::Rule>
{
    static constexpr Domain  domain        = Domain::CityFoundingUnitRule;
    static constexpr int32_t internalError = city_founding_unit::kInternalError;
    static constexpr auto    normalize     = city_founding_unit::NormalizeRequest;
    static constexpr auto    lock          = city_founding_unit::AcquirePublicationLock;
    static constexpr auto    build         = city_founding_unit::BuildCandidate;
    static constexpr auto    commit        = city_founding_unit::CommitCandidate;
};

template <>
struct Registry<naval_city_attack::Rule>
{
    static constexpr Domain  domain        = Domain::NavalCityAttackRule;
    static constexpr int32_t internalError = naval_city_attack::kInternalError;
    static constexpr auto    normalize     = naval_city_attack::NormalizeRequest;
    static constexpr auto    lock          = naval_city_attack::AcquirePublicationLock;
    static constexpr auto    build         = naval_city_attack::BuildCandidate;
    static constexpr auto    commit        = naval_city_attack::CommitCandidate;
};

template <>
struct Registry<shore_ship_attack::Rule>
{
    static constexpr Domain  domain        = Domain::ShoreShipAttackRule;
    static constexpr int32_t internalError = shore_ship_attack::kInternalError;
    static constexpr auto    normalize     = shore_ship_attack::NormalizeRequest;
    static constexpr auto    lock          = shore_ship_attack::AcquirePublicationLock;
    static constexpr auto    build         = shore_ship_attack::BuildCandidate;
    static constexpr auto    commit        = shore_ship_attack::CommitCandidate;
};

template <>
struct Registry<unit_stealth::Rule>
{
    static constexpr Domain  domain        = Domain::UnitStealthRule;
    static constexpr int32_t internalError = unit_stealth::kInternalError;
    static constexpr auto    normalize     = unit_stealth::NormalizeRequest;
    static constexpr auto    lock          = unit_stealth::AcquirePublicationLock;
    static constexpr auto    build         = unit_stealth::BuildCandidate;
    static constexpr auto    commit        = unit_stealth::CommitCandidate;
};

template <>
struct Registry<naval_air_rank::Rule>
{
    static constexpr Domain  domain        = Domain::NavalAirRankRule;
    static constexpr int32_t internalError = naval_air_rank::kInternalError;
    static constexpr auto    normalize     = naval_air_rank::NormalizeRequest;
    static constexpr auto    lock          = naval_air_rank::AcquirePublicationLock;
    static constexpr auto    build         = naval_air_rank::BuildCandidate;
    static constexpr auto    commit        = naval_air_rank::CommitCandidate;
};

template <>
struct Registry<naval_air_upgrade::Rule>
{
    static constexpr Domain  domain        = Domain::NavalAirUpgradeRule;
    static constexpr int32_t internalError = naval_air_upgrade::kInternalError;
    static constexpr auto    normalize     = naval_air_upgrade::NormalizeRequest;
    static constexpr auto    lock          = naval_air_upgrade::AcquirePublicationLock;
    static constexpr auto    build         = naval_air_upgrade::BuildCandidate;
    static constexpr auto    commit        = naval_air_upgrade::CommitCandidate;
};

template <>
struct Registry<unit_body_names::Rule>
{
    static constexpr Domain  domain        = Domain::UnitBodyRule;
    static constexpr int32_t internalError = unit_body_names::kInternalError;
    static constexpr auto    normalize     = unit_body_names::NormalizeRequest;
    static constexpr auto    lock          = unit_body_names::AcquirePublicationLock;
    static constexpr auto    build         = unit_body_names::BuildCandidate;
    static constexpr auto    commit        = unit_body_names::CommitCandidate;
};

template <>
struct Registry<crossbow_archer_unit::Rule>
{
    static constexpr Domain  domain        = Domain::CrossbowArcherUnitRule;
    static constexpr int32_t internalError = crossbow_archer_unit::kInternalError;
    static constexpr auto    normalize     = crossbow_archer_unit::NormalizeRequest;
    static constexpr auto    lock          = crossbow_archer_unit::AcquirePublicationLock;
    static constexpr auto    build         = crossbow_archer_unit::BuildCandidate;
    static constexpr auto    commit        = crossbow_archer_unit::CommitCandidate;
};

template <>
struct Registry<building_veteran::Rule>
{
    static constexpr Domain  domain        = Domain::BuildingVeteranRule;
    static constexpr int32_t internalError = building_veteran::kInternalError;
    static constexpr auto    normalize     = building_veteran::NormalizeRequest;
    static constexpr auto    lock          = building_veteran::AcquirePublicationLock;
    static constexpr auto    build         = building_veteran::BuildCandidate;
    static constexpr auto    commit        = building_veteran::CommitCandidate;
};

template <>
struct Registry<civilization_bonus::Rule>
{
    static constexpr Domain  domain        = Domain::CivilizationBonusRule;
    static constexpr int32_t internalError = civilization_bonus::kInternalError;
    static constexpr auto    normalize     = civilization_bonus::NormalizeRequest;
    static constexpr auto    lock          = civilization_bonus::AcquirePublicationLock;
    static constexpr auto    build         = civilization_bonus::BuildCandidate;
    static constexpr auto    commit        = civilization_bonus::CommitCandidate;
};

template <typename T>
struct Stage
{
    std::vector<T>                      requests;
    std::vector<T>                      removed;
    bool                                exclusive = false;
    std::vector<const IndexedRequest*>  origins;
    std::vector<T>                      candidate;
    std::unique_lock<std::shared_mutex> lock;
};

void locate(PublishResult& result, const IndexedRequest& input) noexcept
{
    result.bundleIndex = input.bundleIndex;
    std::visit([&](const auto& rule)
               {
                   using T = std::decay_t<decltype(rule)>;
                   static_assert(sizeof(rule.ruleId) < sizeof(result.ruleId));
                   result.domain       = Registry<T>::domain;
                   result.nativeResult = Registry<T>::internalError;
                   std::memset(result.ruleId, 0, sizeof(result.ruleId));
                   std::memcpy(result.ruleId, rule.ruleId, sizeof(rule.ruleId));
               },
               input.request);
}

template <typename T>
void acquire(Stage<T>& stage, PublishResult& result)
{
    if (stage.requests.empty() && stage.removed.empty())
    {
        return;
    }
    if (!stage.origins.empty())
        locate(result, *stage.origins.front());
    stage.lock = Registry<T>::lock();
}

template <typename T>
bool prepare(Stage<T>& stage, PublishResult& result)
{
    if (stage.requests.empty() && stage.removed.empty())
    {
        return true;
    }
    size_t  offset = 0;
    int32_t status = Registry<T>::internalError;
    try
    {
        status = Registry<T>::build(stage.requests, stage.candidate, offset, preparationCheckpoint, stage.removed, stage.exclusive);
    }
    catch (...)
    {
        if (!stage.origins.empty())
            locate(result, *stage.origins[offset]);
        return false;
    }
    if (status != 0)
    {
        if (!stage.origins.empty())
            locate(result, *stage.origins[offset]);
        result.nativeResult = status;
        return false;
    }
    return true;
}

template <typename T>
void commit(Stage<T>& stage) noexcept
{
    if (!stage.requests.empty() || !stage.removed.empty())
    {
        Registry<T>::commit(stage.candidate);
    }
}

struct Token
{
    std::string_view name;
    int32_t          value;
};

template <size_t N>
bool mapToken(std::string_view name, const Token (&table)[N], int32_t& out) noexcept
{
    for (const auto& token : table)
    {
        if (token.name == name)
        {
            out = token.value;
            return true;
        }
    }
    return false;
}

// Contract tokens use public constants; native consumer fixtures verify every mapping.
constexpr Token terrains[]      = { { "hill", TERRAIN_HILL }, { "forest", TERRAIN_FOREST } };
constexpr Token civilizations[] = {
    { "aztec", CIVILIZATION_AZTEC }, { "roman", CIVILIZATION_ROMAN }, { "greek", CIVILIZATION_GREEK }, { "mongolian", CIVILIZATION_MONGOLIAN }, { "chinese", CIVILIZATION_CHINESE }
};
constexpr Token unitTypes[] = {
    { "warrior", UNIT_TYPE_WARRIOR }, { "knights", UNIT_TYPE_KNIGHTS }, { "horsemen", UNIT_TYPE_HORSEMEN }, { "phalanx", UNIT_TYPE_PHALANX }, { "archer", UNIT_TYPE_ARCHER }
};
constexpr Token identities[] = {
    { "jaguar_warrior", UNIT_IDENTITY_JAGUAR_WARRIOR }, { "cataphract", UNIT_IDENTITY_CATAPHRACT }, { "keshik", UNIT_IDENTITY_KESHIK }, { "hoplite", UNIT_IDENTITY_HOPLITE }, { "chu_ko_nu", UNIT_IDENTITY_CHU_KO_NU }
};
constexpr Token eras[]              = { { "ancient", UNLOCK_ERA_ANCIENT } };
constexpr Token abilities[]         = { { "knowledge_of_horseback_riding", ERA_ABILITY_KNOWLEDGE_OF_HORSEBACK_RIDING }, { "archers_plus_one_attack", ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK } };
constexpr Token components[]        = { { "production", TERRAIN_YIELD_PRODUCTION } };
constexpr Token terrainOperations[] = { { "add", TERRAIN_YIELD_ADD } };
constexpr Token scalarOperations[]  = { { "add", UNIQUE_UNIT_SCALAR_ADD } };
constexpr Token combatProperties[]  = { { "attack", UNIT_COMBAT_ATTACK }, { "defense", UNIT_COMBAT_DEFENSE } };
constexpr Token scalarProperties[]  = { { "base_attack", UNIQUE_UNIT_SCALAR_BASE_ATTACK }, { "base_defense", UNIQUE_UNIT_SCALAR_BASE_DEFENSE } };
constexpr Token effects[]           = { { "creation_loyalty", UNIT_EFFECT_CREATION_LOYALTY } };
constexpr Token surfaces[]          = {
    { "unique_unit", NATION_SELECT_TEXT_SURFACE_UNIQUE_UNIT },
    { "era_ability", NATION_SELECT_TEXT_SURFACE_ERA_ABILITY }
};
constexpr Token displayForms[] = { { "unit", UNIT_DISPLAY_FORM_UNIT } };

constexpr Token shoreUnits[] = {
    { "warrior", 6 }, { "legion", 8 }, { "archer", 9 }, { "riflemen", 10 }, { "modern_infantry", 11 }, { "horsemen", 12 }, { "knights", 13 }, { "tank", 14 }, { "phalanx", 15 }, { "catapult", 16 }, { "cannon", 17 }, { "artillery", 18 }
};

constexpr Token stealthUnits[] = {
    { "warrior", 6 }, { "legion", 8 }, { "archer", 9 }, { "riflemen", 10 }, { "modern_infantry", 11 }, { "horsemen", 12 }, { "knights", 13 }, { "tank", 14 }, { "phalanx", 15 }, { "catapult", 16 }, { "cannon", 17 }, { "artillery", 18 }, { "submarine", 19 }, { "battleship", 23 }
};

constexpr Token rankClasses[] = { { "ship", naval_air_rank::kClassShip }, { "plane", naval_air_rank::kClassPlane } };

// The value is the bit in the city building word, the building item ID minus 100.
constexpr Token veteranBuildings[] = { { "harbor", 13 } };
constexpr Token veteranClasses[]   = { { "ship", building_veteran::kClassShip }, { "plane", building_veteran::kClassPlane } };

constexpr Token upgradeClasses[] = { { "ship", naval_air_upgrade::kClassShip }, { "plane", naval_air_upgrade::kClassPlane } };
// The nine native upgrade icon keys, in native index order. Any other valid key is a package key.
constexpr Token upgradeIcons[] = {
    { "blitz", 0 }, { "infiltration", 1 }, { "guerilla", 2 }, { "loyalty", 3 }, { "engineer", 4 }, { "leadership", 5 }, { "march", 6 }, { "medic", 7 }, { "scout", 8 }
};
constexpr Token upgradeEffects[] = {
    { "attack_percent", naval_air_upgrade::kEffectAttackPercent },
    { "defense_percent", naval_air_upgrade::kEffectDefensePercent },
    { "movement", naval_air_upgrade::kEffectMovement },
    { "naval_support_percent", naval_air_upgrade::kEffectNavalSupportPercent },
    { "capture_percent", naval_air_upgrade::kEffectCapturePercent }
};
constexpr Token upgradeTargets[] = {
    { "city", naval_air_upgrade::kAgainstCity }, { "ship", naval_air_upgrade::kAgainstShip }, { "air", naval_air_upgrade::kAgainstAir }, { "land", naval_air_upgrade::kAgainstLand }, { "any", naval_air_upgrade::kAgainstAny }
};

template <size_t N>
bool containsToken(const Token (&table)[N], std::string_view value) noexcept
{
    int32_t mapped = 0;
    return mapToken(value, table, mapped);
}

namespace probe                     = custom_civilization_probe;
constexpr Token bonusEras[]         = { { "ancient", probe::kEraAncient }, { "medieval", probe::kEraMedieval }, { "industrial", probe::kEraIndustrial }, { "modern", probe::kEraModern } };
constexpr Token bonusBuildings[]    = { { "temple", probe::kBuildingTemple }, { "market", probe::kBuildingMarket } };
constexpr Token bonusTerrains[]     = { { "plains", probe::kTerrainPlains }, { "forest", probe::kTerrainForest } };
constexpr Token bonusComponents[]   = { { "production", civilization_bonus::kComponentProduction }, { "food", civilization_bonus::kComponentFood } };
constexpr Token bonusOperations[]   = { { "add", civilization_bonus::kOperationAdd } };
constexpr Token bonusUnits[]        = { { "riflemen", probe::kUnitRiflemen } };
constexpr Token bonusProperties[]   = { { "defense", civilization_bonus::kPropertyDefense }, { "attack", civilization_bonus::kPropertyAttack } };
constexpr Token bonusTechnologies[] = { { "railroad", probe::kTechnologyRailroad } };

static_assert(civilization_bonus::kComponentFood == TERRAIN_YIELD_FOOD);
static_assert(civilization_bonus::kComponentProduction == TERRAIN_YIELD_PRODUCTION);
static_assert(civilization_bonus::kOperationAdd == TERRAIN_YIELD_ADD);

constexpr std::string_view bonusKinds[] = { "civilization_starting_building", "civilization_terrain_yield", "civilization_building_cost", "civilization_unit_scalar", "civilization_technology" };

bool isBonusKind(std::string_view kind) noexcept
{
    return std::find(std::begin(bonusKinds), std::end(bonusKinds), kind) != std::end(bonusKinds);
}

std::span<const Token> bonusTokens(std::string_view field) noexcept
{
    if (field == "unlock_era")
        return bonusEras;
    if (field == "building")
        return bonusBuildings;
    if (field == "terrain")
        return bonusTerrains;
    if (field == "component")
        return bonusComponents;
    if (field == "operation")
        return bonusOperations;
    if (field == "unit")
        return bonusUnits;
    if (field == "property")
        return bonusProperties;
    if (field == "technology")
        return bonusTechnologies;
    return {};
}

struct ParameterMapping
{
    std::string_view                     kind;
    std::initializer_list<RuleParameter> parameters;
    int32_t                              nativeEffect;
};

constexpr ParameterMapping parameterMappings[] = {
    { "city_founding_unit", { { "unit", "militia" }, { "upgrades", "loyalty" } }, 1 },
    { "building_yield", { { "civilization", "china" }, { "building", "library" }, { "yield", "gold" } }, BUILDING_EFFECT_CHINESE_LIBRARY_FIXED_GOLD },
    { "wonder_completion_technology", { { "wonder", "stonehenge" }, { "technology", "religion" } }, WONDER_EFFECT_STONEHENGE_RELIGION },
    { "era_technology_ability", { { "technology", "horseback_riding" } }, ERA_ABILITY_KNOWLEDGE_OF_HORSEBACK_RIDING },
    { "era_unit_ability", { { "ability", "archers_plus_one_attack" } }, ERA_ABILITY_ARCHERS_PLUS_ONE_ATTACK },
};

template <size_t N>
bool copyString(std::string_view input, char (&out)[N]) noexcept
{
    if (input.empty() || input.size() >= N || input.find('\0') != std::string_view::npos)
    {
        return false;
    }
    std::memcpy(out, input.data(), input.size());
    return true;
}

// A native token maps to its position; any other valid package key selects kIconPackage.
bool mapUpgradeIcon(std::string_view value, naval_air_upgrade::Rule& rule) noexcept
{
    if (mapToken(value, upgradeIcons, rule.icon))
    {
        return true;
    }
    if (!naval_air_upgrade::IsValidIconKey(value) || !copyString(value, rule.iconKey))
    {
        return false;
    }
    rule.icon = naval_air_upgrade::kIconPackage;
    return true;
}

template <typename T>
bool initialize(RuleIdentity ids, T& rule) noexcept
{
    rule.structSize = sizeof(rule);
    return copyString(ids.providerId, rule.providerId) && copyString(ids.ruleId, rule.ruleId);
}

template <typename T>
bool mapUnit(UnitSelectors unit, T& rule) noexcept
{
    return mapToken(unit.civilization, civilizations, rule.civilization) &&
           mapToken(unit.baseUnitType, unitTypes, rule.baseUnitType) &&
           mapToken(unit.identity, identities, rule.identity);
}

} // namespace

#ifdef RULES_BUNDLE_TESTING
void FailPreparationAfterForTests(int64_t successfulSteps) noexcept
{
    preparationSteps = successfulSteps;
}
#endif

namespace
{

struct PreparedBundle final : PreparedRulesBundle
{
    // Registry acquisition order stays terrain, combat, scalar, movement,
    // effect, production, era, text, building, wonder, founding units, naval attacks, shore attacks, unit stealth, then naval and air rank, then naval and air upgrades, then unit bodies, building veteran, and civilization bonuses.
    std::tuple<Stage<TerrainYieldRule>, Stage<UnitCombatRule>, Stage<UniqueUnitScalarRule>, Stage<UnitMovementRule>, Stage<UnitEffectRule>, Stage<UnitProductionCostRule>, Stage<EraAbilityReplacement>, Stage<NationSelectTextRule>, Stage<BuildingEffectRuleV2>, Stage<WonderEffectRuleV2>, Stage<city_founding_unit::Rule>, Stage<naval_city_attack::Rule>, Stage<shore_ship_attack::Rule>, Stage<unit_stealth::Rule>, Stage<naval_air_rank::Rule>, Stage<naval_air_upgrade::Rule>, Stage<unit_body_names::Rule>, Stage<crossbow_archer_unit::Rule>, Stage<building_veteran::Rule>, Stage<civilization_bonus::Rule>> stages;

    bool committed = false;

    void Commit() noexcept override
    {
        if (committed)
            return;
        committed = true;
        std::apply([](auto&... stage) noexcept
                   {
                       (commit(stage), ...);
                   },
                   stages);
        // Unlock before observers can read the committed registries.
        std::apply([](auto&... stage)
                   {
                       const auto unlock = [](auto& entry)
                       {
                           if (entry.lock.owns_lock())
                               entry.lock.unlock();
                       };
                       (unlock(stage), ...);
                   },
                   stages);
    }
};

std::unique_ptr<PreparedRulesBundle> prepareBundle(const RulesBundle& bundle, const RulesBundle* previous, PublishResult& result) noexcept
{
    result = {};
    if (!bundle.rules.empty())
        locate(result, bundle.rules.front());
    else if (previous && !previous->rules.empty())
        locate(result, previous->rules.front());
    try
    {
        auto  prepared = std::make_unique<PreparedBundle>();
        auto& stages   = prepared->stages;
        if (previous)
        {
            std::apply([](auto&... stage)
                       {
                           ((stage.exclusive = true), ...);
                       },
                       stages);
            for (const auto& input : previous->rules)
                std::visit([&](const auto& rule)
                           {
                               using T = std::decay_t<decltype(rule)>;
                               std::get<Stage<T>>(stages).removed.push_back(rule);
                           },
                           input.request);
        }
        for (const auto& input : bundle.rules)
        {
            locate(result, input);
            bool valid = std::visit([&](const auto& rule)
                                    {
                                        using T = std::decay_t<decltype(rule)>;
                                        T normalized{};
                                        result.nativeResult = Registry<T>::normalize(&rule, normalized);
                                        if (result.nativeResult != 0)
                                        {
                                            return false;
                                        }
                                        result.nativeResult = Registry<T>::internalError;
                                        auto& stage         = std::get<Stage<T>>(stages);
                                        preparationCheckpoint();
                                        stage.requests.push_back(normalized);
                                        preparationCheckpoint();
                                        stage.origins.push_back(&input);
                                        return true;
                                    },
                                    input.request);
            if (!valid)
            {
                return nullptr;
            }
        }
        std::apply([&](auto&... stage)
                   {
                       (acquire(stage, result), ...);
                   },
                   stages);
        const bool ready = std::apply([&](auto&... stage)
                                      {
                                          return (prepare(stage, result) && ...);
                                      },
                                      stages);
        if (!ready)
        {
            return nullptr;
        }
        result.published = true;
        return prepared;
    }
    catch (...)
    {
        return nullptr;
    }
}

} // namespace

std::unique_ptr<PreparedRulesBundle> PrepareRulesBundle(const RulesBundle& next, const RulesBundle& previous, PublishResult& result) noexcept
{
    return prepareBundle(next, &previous, result);
}

PublishResult PublishRulesBundle(const RulesBundle& bundle) noexcept
{
    PublishResult result{};
    auto          prepared = prepareBundle(bundle, nullptr, result);
    if (prepared)
        prepared->Commit();
    return result;
}

int32_t BuildCityFoundingUnitRule(RuleIdentity ids, bool enable, city_founding_unit::Rule& out) noexcept
{
    city_founding_unit::Rule rule{};
    if (!initialize(ids, rule))
    {
        return city_founding_unit::kInvalidArgument;
    }
    rule.enable = enable ? 1 : 0;
    return city_founding_unit::NormalizeRequest(&rule, out);
}

int32_t BuildNavalCityAttackRule(RuleIdentity ids, naval_city_attack::Rule& out) noexcept
{
    naval_city_attack::Rule rule{};
    if (!initialize(ids, rule))
    {
        return naval_city_attack::kInvalidArgument;
    }
    return naval_city_attack::NormalizeRequest(&rule, out);
}

int32_t BuildShoreShipAttackRule(RuleIdentity ids, std::span<const std::string_view> units, shore_ship_attack::Rule& out) noexcept
{
    shore_ship_attack::Rule rule{};
    if (!initialize(ids, rule))
    {
        return shore_ship_attack::kInvalidArgument;
    }
    for (const auto unit : units)
    {
        int32_t type = 0;
        if (!mapToken(unit, shoreUnits, type) || (rule.unitMask & (1u << type)) != 0)
        {
            return shore_ship_attack::kInvalidArgument;
        }
        rule.unitMask |= 1u << type;
    }
    return shore_ship_attack::NormalizeRequest(&rule, out);
}

int32_t BuildUnitStealthRule(RuleIdentity ids, std::span<const std::string_view> units, std::span<const std::string_view> detectors, int32_t movement, unit_stealth::Rule& out) noexcept
{
    unit_stealth::Rule rule{};
    if (!initialize(ids, rule))
    {
        return unit_stealth::kInvalidArgument;
    }
    const auto addAll = [](std::span<const std::string_view> names, uint32_t& mask)
    {
        for (const auto name : names)
        {
            int32_t type = 0;
            if (!mapToken(name, stealthUnits, type) || (mask & (1u << type)) != 0)
            {
                return false;
            }
            mask |= 1u << type;
        }
        return true;
    };
    if (!addAll(units, rule.unitMask) || !addAll(detectors, rule.detectorMask))
    {
        return unit_stealth::kInvalidArgument;
    }
    rule.movement = movement;
    return unit_stealth::NormalizeRequest(&rule, out);
}

int32_t BuildNavalAirRankRule(RuleIdentity ids, std::span<const std::string_view> classes, naval_air_rank::Rule& out) noexcept
{
    naval_air_rank::Rule rule{};
    if (!initialize(ids, rule))
    {
        return naval_air_rank::kInvalidArgument;
    }
    for (const auto name : classes)
    {
        int32_t bit = 0;
        if (!mapToken(name, rankClasses, bit) || (rule.classMask & bit) != 0)
        {
            return naval_air_rank::kInvalidArgument;
        }
        rule.classMask |= bit;
    }
    return naval_air_rank::NormalizeRequest(&rule, out);
}

int32_t BuildNavalAirUpgradeRule(RuleIdentity ids, const UpgradeFields& fields, naval_air_upgrade::Rule& out, const char** reason) noexcept
{
    naval_air_upgrade::Rule rule{};
    const auto              fail = [&](const char* field)
    {
        if (reason)
            *reason = field;
        return naval_air_upgrade::kInvalidArgument;
    };
    if (!initialize(ids, rule))
    {
        return fail("id: invalid");
    }
    rule.slot   = fields.slot;
    rule.amount = fields.amount;
    // Absent `against` stays kAgainstNone; every other field must name a token.
    if (!mapToken(fields.unitClass, upgradeClasses, rule.unitClass))
        return fail("class: invalid token");
    if (!mapUpgradeIcon(fields.icon, rule))
        return fail("icon: invalid token");
    if (!mapToken(fields.effect, upgradeEffects, rule.effect))
        return fail("effect: invalid token");
    if (!fields.against.empty() && !mapToken(fields.against, upgradeTargets, rule.against))
        return fail("against: invalid token");
    if (!copyString(fields.name, rule.name))
        return fail(naval_air_upgrade::kNameReason);
    if (!copyString(fields.moniker, rule.moniker))
        return fail(naval_air_upgrade::kMonikerReason);
    if (!copyString(fields.description, rule.description))
        return fail(naval_air_upgrade::kDescriptionReason);
    if (const char* invalid = naval_air_upgrade::InvalidReason(rule))
        return fail(invalid);
    return naval_air_upgrade::NormalizeRequest(&rule, out);
}

int32_t BuildUnitBodyRule(RuleIdentity ids, std::string_view identity, std::string_view body, unit_body_names::Rule& out) noexcept
{
    unit_body_names::Rule rule{};
    if (!initialize(ids, rule) || !mapToken(identity, identities, rule.identity) ||
        !copyString(body, rule.body))
    {
        return unit_body_names::kInvalidArgument;
    }
    return unit_body_names::NormalizeRequest(&rule, out);
}

int32_t BuildCrossbowArcherUnitRule(RuleIdentity ids, int32_t attack, int32_t defense, int32_t production, std::string_view body, crossbow_archer_unit::Rule& out) noexcept
{
    crossbow_archer_unit::Rule rule{};
    if (!initialize(ids, rule) || (!body.empty() && !copyString(body, rule.body)))
    {
        return crossbow_archer_unit::kInvalidArgument;
    }
    rule.attack     = attack;
    rule.defense    = defense;
    rule.production = production;
    return crossbow_archer_unit::NormalizeRequest(&rule, out);
}

int32_t BuildBuildingVeteranRule(RuleIdentity ids, std::string_view building, std::string_view unitClass, building_veteran::Rule& out) noexcept
{
    building_veteran::Rule rule{};
    int32_t                bit = 0;
    if (!initialize(ids, rule) || !mapToken(building, veteranBuildings, bit) || !mapToken(unitClass, veteranClasses, rule.classMask))
    {
        return building_veteran::kInvalidArgument;
    }
    rule.buildingMask = 1u << bit;
    return building_veteran::NormalizeRequest(&rule, out);
}

int32_t BuildCivilizationBonusRule(RuleIdentity ids, std::string_view kind, BonusSelectors selectors, int32_t value, civilization_bonus::Rule& out) noexcept
{
    using civilization_bonus::Kind;
    civilization_bonus::Rule rule{};
    const auto               empty = [](auto... fields)
    {
        return (fields.empty() && ...);
    };
    bool valid = initialize(ids, rule) && civilization_bonus::IsPackageId(selectors.civilization) &&
                 copyString(selectors.civilization, rule.civilization);
    if (valid && kind == bonusKinds[0])
    {
        rule.kind = Kind::StartingBuilding;
        valid     = value == 0 && empty(selectors.unlockEra, selectors.terrain, selectors.component, selectors.operation, selectors.unit, selectors.property, selectors.technology) &&
                    mapToken(selectors.building, bonusBuildings, rule.target);
    }
    else if (valid && kind == bonusKinds[1])
    {
        rule.kind  = Kind::TerrainYield;
        rule.value = value;
        valid      = empty(selectors.building, selectors.unit, selectors.property, selectors.technology) &&
                     mapToken(selectors.unlockEra, bonusEras, rule.unlockEra) && mapToken(selectors.terrain, bonusTerrains, rule.target) &&
                     mapToken(selectors.component, bonusComponents, rule.attribute) && mapToken(selectors.operation, bonusOperations, rule.operation);
    }
    else if (valid && kind == bonusKinds[2])
    {
        rule.kind  = Kind::BuildingCost;
        rule.value = value;
        valid      = empty(selectors.terrain, selectors.component, selectors.operation, selectors.unit, selectors.property, selectors.technology) &&
                     mapToken(selectors.unlockEra, bonusEras, rule.unlockEra) && mapToken(selectors.building, bonusBuildings, rule.target);
    }
    else if (valid && kind == bonusKinds[3])
    {
        rule.kind  = Kind::UnitScalar;
        rule.value = value;
        valid      = empty(selectors.building, selectors.terrain, selectors.component, selectors.technology) &&
                     mapToken(selectors.unlockEra, bonusEras, rule.unlockEra) && mapToken(selectors.unit, bonusUnits, rule.target) &&
                     mapToken(selectors.property, bonusProperties, rule.attribute) && mapToken(selectors.operation, bonusOperations, rule.operation);
    }
    else if (valid && kind == bonusKinds[4])
    {
        rule.kind = Kind::Technology;
        valid     = value == 0 && empty(selectors.building, selectors.terrain, selectors.component, selectors.operation, selectors.unit, selectors.property) &&
                    mapToken(selectors.unlockEra, bonusEras, rule.unlockEra) && mapToken(selectors.technology, bonusTechnologies, rule.target);
    }
    else
    {
        valid = false;
    }
    if (!valid)
    {
        return civilization_bonus::kInvalidArgument;
    }
    return civilization_bonus::NormalizeRequest(&rule, out);
}

bool IsContractToken(std::string_view kind, std::string_view field, std::string_view value) noexcept
{
    if (kind == "building_veteran")
    {
        return (field == "building" && containsToken(veteranBuildings, value)) || (field == "class" && containsToken(veteranClasses, value));
    }
    if (kind == "shore_ship_attack")
    {
        return field == "units" && containsToken(shoreUnits, value);
    }
    if (kind == "unit_stealth")
    {
        return (field == "units" || field == "detectors") && containsToken(stealthUnits, value);
    }
    if (kind == "naval_air_rank")
    {
        return field == "classes" && containsToken(rankClasses, value);
    }
    if (kind == "naval_air_upgrade")
    {
        if (field == "class")
            return containsToken(upgradeClasses, value);
        if (field == "icon")
            return containsToken(upgradeIcons, value) || naval_air_upgrade::IsValidIconKey(value);
        if (field == "effect")
            return containsToken(upgradeEffects, value);
        return field == "against" && containsToken(upgradeTargets, value);
    }
    if (isBonusKind(kind))
    {
        if (field == "civilization")
            return civilization_bonus::IsPackageId(value);
        const auto tokens = bonusTokens(field);
        return std::any_of(tokens.begin(), tokens.end(), [&](const Token& token)
                           {
                               return token.name == value;
                           });
    }
    bool parameterField = false;
    for (const auto& mapping : parameterMappings)
    {
        if (mapping.kind != kind)
            continue;
        for (const auto& parameter : mapping.parameters)
        {
            if (parameter.field == field)
            {
                parameterField = true;
                if (parameter.value == value)
                    return true;
            }
        }
    }
    if (parameterField)
        return false;
    int32_t mapped = 0;
    if (field == "civilization")
        return mapToken(value, civilizations, mapped);
    if (field == "base_unit_type")
        return mapToken(value, unitTypes, mapped);
    if (field == "identity")
        return mapToken(value, identities, mapped);
    if (field == "terrain")
        return mapToken(value, terrains, mapped);
    if (field == "component")
        return mapToken(value, components, mapped);
    if (field == "operation")
        return kind == "terrain_yield" ? mapToken(value, terrainOperations, mapped) : mapToken(value, scalarOperations, mapped);
    if (field == "property")
        return kind == "unit_combat" ? mapToken(value, combatProperties, mapped) : mapToken(value, scalarProperties, mapped);
    if (field == "effect")
        return mapToken(value, effects, mapped);
    if (field == "unlock_era")
        return mapToken(value, eras, mapped);
    if (field == "ability")
        return mapToken(value, abilities, mapped);
    if (field == "surface")
        return mapToken(value, surfaces, mapped);
    if (field == "display_form")
        return mapToken(value, displayForms, mapped);
    return false;
}

int32_t MapRuleParameters(std::string_view kind, std::initializer_list<RuleParameter> parameters) noexcept
{
    for (const auto& mapping : parameterMappings)
    {
        if (mapping.kind == kind && mapping.parameters.size() == parameters.size() &&
            std::all_of(mapping.parameters.begin(), mapping.parameters.end(), [&](const auto& supported)
                        {
                            return std::any_of(parameters.begin(), parameters.end(), [&](const auto& parameter)
                                               {
                                                   return parameter.field == supported.field && parameter.value == supported.value;
                                               });
                        }))
        {
            return mapping.nativeEffect;
        }
    }
    return 0;
}

std::string SupportedRuleParameterValues(std::string_view kind, std::string_view field)
{
    std::string values;
    const auto  append = [&](std::string_view value)
    {
        if (!values.empty())
            values += ", ";
        values += value;
    };
    if (kind == "building_veteran")
    {
        if (field == "building")
        {
            for (const auto& token : veteranBuildings)
                append(token.name);
        }
        else if (field == "class")
        {
            for (const auto& token : veteranClasses)
                append(token.name);
        }
        return values;
    }
    if (kind == "shore_ship_attack")
    {
        if (field == "units")
        {
            for (const auto& token : shoreUnits)
                append(token.name);
        }
        return values;
    }
    if (kind == "unit_stealth")
    {
        if (field == "units" || field == "detectors")
        {
            for (const auto& token : stealthUnits)
                append(token.name);
        }
        return values;
    }
    if (kind == "naval_air_rank")
    {
        if (field == "classes")
        {
            for (const auto& token : rankClasses)
                append(token.name);
        }
        return values;
    }
    if (kind == "naval_air_upgrade")
    {
        const auto list = [&](const auto& table)
        {
            for (const auto& token : table)
                append(token.name);
        };
        if (field == "class")
            list(upgradeClasses);
        else if (field == "icon")
            list(upgradeIcons);
        else if (field == "effect")
            list(upgradeEffects);
        else if (field == "against")
            list(upgradeTargets);
    }
    if (isBonusKind(kind))
    {
        for (const auto& token : bonusTokens(field))
            append(token.name);
        return values;
    }
    for (const auto& mapping : parameterMappings)
    {
        if (mapping.kind == kind)
        {
            for (const auto& parameter : mapping.parameters)
            {
                if (parameter.field == field)
                    append(parameter.value);
            }
        }
    }
    if (values.empty() && (kind == "era_technology_ability" || kind == "era_unit_ability"))
    {
        if (field == "civilization")
        {
            for (const auto& token : civilizations)
                append(token.name);
        }
        else if (field == "unlock_era")
        {
            for (const auto& token : eras)
                append(token.name);
        }
    }
    return values;
}

int32_t BuildTerrainYieldRule(RuleIdentity ids, std::string_view terrain, std::string_view component, std::string_view operation, int32_t value, TerrainYieldRule& out) noexcept
{
    TerrainYieldRule rule{};
    if (!initialize(ids, rule) || !mapToken(terrain, terrains, rule.terrain) ||
        !mapToken(component, components, rule.component) ||
        !mapToken(operation, terrainOperations, rule.operation))
    {
        return TERRAIN_YIELD_RULES_ERR_INVALID_ARGUMENT;
    }
    rule.value = value;
    return terrain_yield_rules::NormalizeRequest(&rule, out);
}

int32_t BuildUnitCombatRule(RuleIdentity ids, UnitSelectors unit, std::string_view terrain, std::string_view property, int32_t percentageDelta, UnitCombatRule& out) noexcept
{
    UnitCombatRule rule{};
    if (!initialize(ids, rule) || !mapUnit(unit, rule) ||
        !mapToken(terrain, terrains, rule.terrain) ||
        !mapToken(property, combatProperties, rule.property))
    {
        return UNIT_COMBAT_RULES_ERR_INVALID_ARGUMENT;
    }
    rule.percentageDelta = percentageDelta;
    return unit_combat_rules::NormalizeRequest(&rule, out);
}

int32_t BuildUniqueUnitScalarRule(RuleIdentity ids, UnitSelectors unit, std::string_view property, std::string_view operation, int32_t value, UniqueUnitScalarRule& out) noexcept
{
    UniqueUnitScalarRule rule{};
    if (!initialize(ids, rule) || !mapUnit(unit, rule) ||
        !mapToken(property, scalarProperties, rule.property) ||
        !mapToken(operation, scalarOperations, rule.operation))
    {
        return UNIQUE_UNIT_RULES_ERR_INVALID_ARGUMENT;
    }
    rule.value = value;
    return unique_unit_rules::NormalizeRequest(&rule, out);
}

int32_t BuildUnitMovementRule(RuleIdentity ids, UnitSelectors unit, int32_t value, UnitMovementRule& out) noexcept
{
    UnitMovementRule rule{};
    if (!initialize(ids, rule) || !mapUnit(unit, rule))
    {
        return UNIT_MOVEMENT_RULES_ERR_INVALID_ARGUMENT;
    }
    rule.value = value;
    return unit_movement_rules::NormalizeRequest(&rule, out);
}

int32_t BuildUnitEffectRule(RuleIdentity ids, UnitSelectors unit, std::string_view effect, UnitEffectRule& out) noexcept
{
    UnitEffectRule rule{};
    if (!initialize(ids, rule) || !mapUnit(unit, rule) ||
        !mapToken(effect, effects, rule.effect))
    {
        return UNIT_EFFECT_RULES_ERR_INVALID_ARGUMENT;
    }

    return unit_effect_rules::NormalizeRequest(&rule, out);
}

int32_t BuildUnitProductionCostRule(RuleIdentity ids, UnitSelectors unit, int32_t percentageDelta, UnitProductionCostRule& out) noexcept
{
    UnitProductionCostRule rule{};
    if (!initialize(ids, rule) || !mapUnit(unit, rule))
    {
        return UNIT_PRODUCTION_COST_RULES_ERR_INVALID_ARGUMENT;
    }
    rule.percentageDelta = percentageDelta;
    return unit_production_cost_rules::NormalizeRequest(&rule, out);
}

int32_t BuildEraTechnologyAbility(RuleIdentity ids, std::string_view civilization, std::string_view unlockEra, std::string_view technology, EraAbilityReplacement& out) noexcept
{
    EraAbilityReplacement rule{};
    rule.replacementAbility = MapRuleParameters("era_technology_ability", { { "technology", technology } });
    if (!initialize(ids, rule) || !mapToken(civilization, civilizations, rule.civilization) ||
        !mapToken(unlockEra, eras, rule.unlockEra) ||
        rule.replacementAbility == 0)
    {
        return ERA_ABILITIES_ERR_INVALID_ARGUMENT;
    }

    return unique_era_abilities::NormalizeRequest(&rule, out);
}

int32_t BuildEraUnitAbility(RuleIdentity ids, std::string_view civilization, std::string_view unlockEra, std::string_view ability, EraAbilityReplacement& out) noexcept
{
    EraAbilityReplacement rule{};
    rule.replacementAbility = MapRuleParameters("era_unit_ability", { { "ability", ability } });
    if (!initialize(ids, rule) || !mapToken(civilization, civilizations, rule.civilization) ||
        !mapToken(unlockEra, eras, rule.unlockEra) ||
        rule.replacementAbility == 0)
    {
        return ERA_ABILITIES_ERR_INVALID_ARGUMENT;
    }

    return unique_era_abilities::NormalizeRequest(&rule, out);
}

int32_t BuildNationSelectTextRule(RuleIdentity ids, TextSelectors selectors, std::string_view text, NationSelectTextRule& out) noexcept
{
    NationSelectTextRule rule{};
    if (!initialize(ids, rule) || !copyString(text, rule.text) ||
        !mapToken(selectors.surface, surfaces, rule.surface) ||
        !mapToken(selectors.civilization, civilizations, rule.civilization))
    {
        return NATION_SELECT_TEXT_ERR_INVALID_ARGUMENT;
    }
    if (rule.surface == NATION_SELECT_TEXT_SURFACE_UNIQUE_UNIT)
    {
        if (!selectors.unlockEra.empty() || !selectors.ability.empty() ||
            !mapUnit(UnitSelectors{ selectors.civilization, selectors.baseUnitType, selectors.identity }, rule) ||
            !mapToken(selectors.displayForm, displayForms, rule.displayForm))
        {
            return NATION_SELECT_TEXT_ERR_INVALID_ARGUMENT;
        }
        rule.unlockEra = NATION_SELECT_TEXT_SELECTOR_UNUSED;
        rule.ability   = 0;
    }
    else
    {
        if (!selectors.baseUnitType.empty() || !selectors.identity.empty() ||
            !selectors.displayForm.empty() ||
            !mapToken(selectors.unlockEra, eras, rule.unlockEra) ||
            !mapToken(selectors.ability, abilities, rule.ability))
        {
            return NATION_SELECT_TEXT_ERR_INVALID_ARGUMENT;
        }
        rule.baseUnitType = NATION_SELECT_TEXT_SELECTOR_UNUSED;
        rule.identity     = NATION_SELECT_TEXT_SELECTOR_UNUSED;
        rule.displayForm  = NATION_SELECT_TEXT_SELECTOR_UNUSED;
    }
    return nation_select_text::NormalizeRequest(&rule, out);
}

} // namespace rerevved::rules_bundle
