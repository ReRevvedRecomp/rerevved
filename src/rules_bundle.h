#pragma once

#include "building_veteran_rules.h"
#include "city_founding_unit_rules.h"
#include "civilization_bonus_rules.h"
#include "crossbow_archer_unit.h"
#include "naval_air_rank_rules.h"
#include "naval_air_upgrade_rules.h"
#include "naval_city_attack_rules.h"
#include "shore_ship_attack_rules.h"
#include "unit_body_names.h"
#include "unit_stealth_rules.h"

#include <building_effect_rules.h>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <nation_select_text.h>
#include <span>
#include <string>
#include <string_view>
#include <terrain_yield_rules.h>
#include <unique_era_abilities.h>
#include <unique_unit_rules.h>
#include <unit_combat_rules.h>
#include <unit_effect_rules.h>
#include <unit_movement_rules.h>
#include <unit_production_cost_rules.h>
#include <variant>
#include <vector>
#include <wonder_effect_rules.h>

namespace rerevved::rules_bundle
{

using NativeRequest = std::variant<TerrainYieldRule, UnitCombatRule, UniqueUnitScalarRule, UnitMovementRule, UnitEffectRule, UnitProductionCostRule, EraAbilityReplacement, NationSelectTextRule, BuildingEffectRuleV2, WonderEffectRuleV2, city_founding_unit::Rule, naval_city_attack::Rule, shore_ship_attack::Rule, unit_stealth::Rule, naval_air_rank::Rule, naval_air_upgrade::Rule, unit_body_names::Rule, crossbow_archer_unit::Rule, building_veteran::Rule, civilization_bonus::Rule>;

struct IndexedRequest
{
    size_t        bundleIndex;
    NativeRequest request;
};

struct RulesBundle
{
    std::vector<IndexedRequest> rules;
};
enum class Domain
{
    TerrainYieldRule,
    UnitCombatRule,
    UniqueUnitScalarRule,
    UnitMovementRule,
    UnitEffectRule,
    UnitProductionCostRule,
    EraAbilityReplacement,
    NationSelectTextRule,
    BuildingEffectRule,
    WonderEffectRule,
    CityFoundingUnitRule,
    NavalCityAttackRule,
    ShoreShipAttackRule,
    UnitStealthRule,
    NavalAirRankRule,
    NavalAirUpgradeRule,
    UnitBodyRule,
    CrossbowArcherUnitRule,
    BuildingVeteranRule,
    CivilizationBonusRule
};

struct PublishResult
{
    bool    published    = false;
    size_t  bundleIndex  = 0;
    Domain  domain       = Domain::TerrainYieldRule;
    int32_t nativeResult = 0;
    char    ruleId[TERRAIN_YIELD_RULE_ID_CAPACITY + 1]{};
};

class PreparedRulesBundle
{
public:
    virtual ~PreparedRulesBundle() = default;
    virtual void Commit() noexcept = 0;
};

// Holds every affected domain lock until commit or destruction. An empty next
// bundle removes all preceding owned records. Unrelated registrations survive.
std::unique_ptr<PreparedRulesBundle> PrepareRulesBundle(const RulesBundle& next, const RulesBundle& previous, PublishResult& result) noexcept;

PublishResult PublishRulesBundle(const RulesBundle& bundle) noexcept;

#ifdef RULES_BUNDLE_TESTING
// Zero fails the next preparation step; negative disables injection.
// Thread-local so concurrent readers and other publishers are unaffected.
void FailPreparationAfterForTests(int64_t successfulSteps) noexcept;
#endif

struct RuleIdentity
{
    std::string_view providerId;
    std::string_view ruleId;
};

struct UnitSelectors
{
    std::string_view civilization;
    std::string_view baseUnitType;
    std::string_view identity;
};

struct TextSelectors
{
    std::string_view surface;
    std::string_view civilization;
    std::string_view unlockEra;
    std::string_view ability;
    std::string_view baseUnitType;
    std::string_view identity;
    std::string_view displayForm;
};

// The text fields and tokens of a naval_air_upgrade rule. `against` is empty when absent.
// `icon` is a native token or a package key.
struct UpgradeFields
{
    std::string_view unitClass;
    std::string_view icon;
    std::string_view effect;
    std::string_view against;
    std::string_view name;
    std::string_view moniker;
    std::string_view description;
    int32_t          slot;
    int32_t          amount;
};

struct BonusSelectors
{
    std::string_view civilization;
    std::string_view unlockEra;
    std::string_view building;
    std::string_view terrain;
    std::string_view component;
    std::string_view operation;
    std::string_view unit;
    std::string_view property;
    std::string_view technology;
};

bool IsContractToken(std::string_view kind, std::string_view field, std::string_view value) noexcept;

struct RuleParameter
{
    std::string_view field;
    std::string_view value;
};

int32_t     MapRuleParameters(std::string_view kind, std::initializer_list<RuleParameter> parameters) noexcept;
std::string SupportedRuleParameterValues(std::string_view kind, std::string_view field);

// Builders return native domain result codes and leave output unchanged on failure.
int32_t BuildTerrainYieldRule(RuleIdentity ids, std::string_view terrain, std::string_view component, std::string_view operation, int32_t value, TerrainYieldRule& out) noexcept;
int32_t BuildUnitCombatRule(RuleIdentity ids, UnitSelectors unit, std::string_view terrain, std::string_view property, int32_t percentageDelta, UnitCombatRule& out) noexcept;
int32_t BuildUniqueUnitScalarRule(RuleIdentity ids, UnitSelectors unit, std::string_view property, std::string_view operation, int32_t value, UniqueUnitScalarRule& out) noexcept;
int32_t BuildUnitMovementRule(RuleIdentity ids, UnitSelectors unit, int32_t value, UnitMovementRule& out) noexcept;
int32_t BuildUnitEffectRule(RuleIdentity ids, UnitSelectors unit, std::string_view effect, UnitEffectRule& out) noexcept;
int32_t BuildUnitProductionCostRule(RuleIdentity ids, UnitSelectors unit, int32_t percentageDelta, UnitProductionCostRule& out) noexcept;
int32_t BuildEraTechnologyAbility(RuleIdentity ids, std::string_view civilization, std::string_view unlockEra, std::string_view technology, EraAbilityReplacement& out) noexcept;
int32_t BuildEraUnitAbility(RuleIdentity ids, std::string_view civilization, std::string_view unlockEra, std::string_view ability, EraAbilityReplacement& out) noexcept;
int32_t BuildNationSelectTextRule(RuleIdentity ids, TextSelectors selectors, std::string_view text, NationSelectTextRule& out) noexcept;
int32_t BuildCityFoundingUnitRule(RuleIdentity ids, bool enable, city_founding_unit::Rule& out) noexcept;
int32_t BuildNavalCityAttackRule(RuleIdentity ids, naval_city_attack::Rule& out) noexcept;
int32_t BuildShoreShipAttackRule(RuleIdentity ids, std::span<const std::string_view> units, shore_ship_attack::Rule& out) noexcept;
int32_t BuildUnitStealthRule(RuleIdentity ids, std::span<const std::string_view> units, std::span<const std::string_view> detectors, int32_t movement, unit_stealth::Rule& out) noexcept;
// An empty `classes` selects both classes.
int32_t BuildNavalAirRankRule(RuleIdentity ids, std::span<const std::string_view> classes, naval_air_rank::Rule& out) noexcept;
// On failure `reason`, when given, is "field: reason".
int32_t BuildNavalAirUpgradeRule(RuleIdentity ids, const UpgradeFields& fields, naval_air_upgrade::Rule& out, const char** reason = nullptr) noexcept;
int32_t BuildUnitBodyRule(RuleIdentity ids, std::string_view identity, std::string_view body, unit_body_names::Rule& out) noexcept;
int32_t BuildCrossbowArcherUnitRule(RuleIdentity ids, int32_t attack, int32_t defense, int32_t production, std::string_view body, crossbow_archer_unit::Rule& out) noexcept;
int32_t BuildBuildingVeteranRule(RuleIdentity ids, std::string_view building, std::string_view unitClass, building_veteran::Rule& out) noexcept;
// `value` is zero for kinds that have neither a value nor a percentage delta.
int32_t BuildCivilizationBonusRule(RuleIdentity ids, std::string_view kind, BonusSelectors selectors, int32_t value, civilization_bonus::Rule& out) noexcept;

} // namespace rerevved::rules_bundle
