#include "mod_script_rules.h"
#include "gameplay_session_settings.h"
#include "host_settings.h"
#include "rules_bundle.h"
#include <algorithm>
#include <array>
#include <building_effect_rules.h>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>
#include <wonder_effect_rules.h>

#include <rex/logging.h>
#include <rex/ui/notifications.h>

namespace rerevved
{
namespace
{

using namespace rex::system;
using namespace rules_bundle;
using Value = ModScriptValue;
using Type  = Value::Type;

struct Schema
{
    std::string_view                        kind;
    std::initializer_list<std::string_view> fields;
};

const Schema schemas[] = {
    { "terrain_yield", { "terrain", "component", "operation", "value" } },
    { "unit_combat", { "civilization", "base_unit_type", "identity", "terrain", "property", "percentage_delta" } },
    { "unique_unit_scalar", { "civilization", "base_unit_type", "identity", "property", "operation", "value" } },
    { "unit_movement", { "civilization", "base_unit_type", "identity", "value" } },
    { "unit_effect", { "civilization", "base_unit_type", "identity", "effect" } },
    { "unit_production_cost", { "civilization", "base_unit_type", "identity", "percentage_delta" } },
    { "era_technology_ability", { "civilization", "unlock_era", "technology" } },
    { "nation_select_text", { "surface", "text", "civilization" } },
    { "building_yield", { "civilization", "building", "yield", "amount" } },
    { "wonder_completion_technology", { "wonder", "technology" } },
    { "city_founding_unit", { "unit", "upgrades" } },
    { "naval_city_attack", {} },
    { "shore_ship_attack", { "units" } },
    { "unit_stealth", { "units", "detectors", "movement" } },
    { "naval_air_rank", {} },
    { "naval_air_upgrade", { "class", "slot", "name", "moniker", "description", "icon", "effect", "amount" } },
    { "unit_body", { "identity", "body" } },
    { "crossbow_archer_unit", { "attack", "defense", "production" } },
    { "era_unit_ability", { "civilization", "unlock_era", "ability" } },
    { "building_veteran", { "building", "class" } },
    { "civilization_starting_building", { "civilization", "building" } },
    { "civilization_terrain_yield", { "civilization", "unlock_era", "terrain", "component", "operation", "value" } },
    { "civilization_building_cost", { "civilization", "unlock_era", "building", "percentage_delta" } },
    { "civilization_unit_scalar", { "civilization", "unlock_era", "unit", "property", "operation", "value" } },
    { "civilization_technology", { "civilization", "unlock_era", "technology" } },
};

struct EffectRequest
{
    std::string                                            locator;
    std::variant<BuildingEffectRuleV2, WonderEffectRuleV2> rule;
};

#ifdef RULES_BUNDLE_TESTING
void (*observeBuildingEffect)(const BuildingEffectRuleV2&) = nullptr;
void (*observeWonderEffect)(const WonderEffectRuleV2&)     = nullptr;
#endif

template <typename Rule>
Rule effectRequest(std::string_view provider, std::string_view id, int32_t effect, int32_t amount)
{
    Rule rule{};
    rule.structSize = sizeof(rule);
    std::memcpy(rule.providerId, provider.data(), provider.size());
    std::memcpy(rule.ruleId, id.data(), id.size());
    rule.effect = effect;
    rule.amount = amount;
    return rule;
}

const char* typeName(Type type)
{
    switch (type)
    {
        case Type::kBoolean:
            return "boolean";
        case Type::kInteger:
            return "integer";
        case Type::kNumber:
            return "number";
        case Type::kString:
            return "string";
        case Type::kTable:
            return "table";
    }
    return "unknown";
}

[[noreturn]] void fail(const std::string& locator, std::string message, ModScriptStage stage = ModScriptStage::kSchema)
{
    throw ModScriptPublishResult{ false, stage, locator + ": " + message };
}

const Value& field(const Value& table, std::string_view name, const std::string& locator)
{
    for (const auto& entry : table.entries)
    {
        if (entry.key.type == Type::kString && entry.key.string == name)
        {
            return entry.value;
        }
    }
    fail(locator, "field " + std::string(name) + ": required");
}

std::string_view stringField(const Value& table, std::string_view name, const std::string& locator)
{
    const auto& value = field(table, name, locator);
    if (value.type != Type::kString)
    {
        fail(locator, "field " + std::string(name) + ": expected string, got " + typeName(value.type));
    }
    if (value.string.find('\0') != std::string::npos)
    {
        fail(locator, "field " + std::string(name) + ": embedded NUL");
    }
    return value.string;
}

std::string_view upgradeField(const Value& table, const std::string& locator)
{
    const auto& value = field(table, "upgrades", locator);
    if (value.type != Type::kTable || value.entries.size() != 1 ||
        value.entries[0].key.type != Type::kInteger || value.entries[0].key.integer != 1 ||
        value.entries[0].value.type != Type::kString)
    {
        fail(locator, "field upgrades: expected dense array containing one upgrade; supported values: " + SupportedRuleParameterValues("city_founding_unit", "upgrades"));
    }
    return value.entries[0].value.string;
}

std::vector<std::string_view> unitListField(const Value& table, std::string_view kind, std::string_view name, size_t minimum, size_t maximum, const std::string& locator)
{
    const auto  supported = SupportedRuleParameterValues(kind, name);
    const auto  label     = "field " + std::string(name);
    const auto  shape     = label + ": expected dense array of " + std::to_string(minimum) + " to " + std::to_string(maximum) + " distinct " + std::string(name == "classes" ? "classes" : "units") + "; supported values: " + supported;
    const auto& value     = field(table, name, locator);
    if (value.type != Type::kTable || value.entries.size() < minimum || value.entries.size() > maximum)
    {
        fail(locator, shape);
    }
    std::vector<std::string_view> units;
    for (size_t i = 0; i < value.entries.size(); ++i)
    {
        const auto& entry = value.entries[i];
        if (entry.key.type != Type::kInteger || entry.key.integer != static_cast<int64_t>(i + 1) || entry.value.type != Type::kString)
        {
            fail(locator, shape);
        }
        if (!IsContractToken(kind, name, entry.value.string))
        {
            fail(locator, label + ": unsupported value; supported values: " + supported);
        }
        if (std::find(units.begin(), units.end(), entry.value.string) != units.end())
        {
            fail(locator, label + ": duplicate value " + entry.value.string + "; supported values: " + supported);
        }
        units.push_back(entry.value.string);
    }
    return units;
}

int32_t integerField(const Value& table, std::string_view name, const std::string& locator)
{
    const auto& value = field(table, name, locator);
    if (value.type == Type::kInteger)
    {
        if (value.integer >= INT32_MIN && value.integer <= INT32_MAX)
        {
            return static_cast<int32_t>(value.integer);
        }
    }
    else if (value.type == Type::kNumber)
    {
        if (std::isfinite(value.number) && std::trunc(value.number) == value.number &&
            value.number >= INT32_MIN && value.number <= INT32_MAX)
        {
            return static_cast<int32_t>(value.number);
        }
    }
    else
    {
        fail(locator, "field " + std::string(name) + ": expected integer, got " + typeName(value.type));
    }
    fail(locator, "field " + std::string(name) + ": expected finite integral signed 32-bit value");
}

void checkId(std::string_view id, const std::string& locator, std::string_view name)
{
    const auto alnum = [](char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    if (id.empty() || id.size() > 63 || !alnum(id.front()) ||
        !std::all_of(id.begin(), id.end(), [&](char c)
                     {
                         return alnum(c) || c == '.' || c == '_' || c == '-';
                     }))
    {
        fail(locator, "field " + std::string(name) + ": expected 1..63 ID bytes, lowercase letter or digit first, then [a-z0-9._-]");
    }
}

void checkTable(const Value& table, const std::string& locator)
{
    if (table.type != Type::kTable)
    {
        fail(locator, std::string("expected table, got ") + typeName(table.type));
    }
    for (size_t i = 0; i < table.entries.size(); ++i)
    {
        const auto& key = table.entries[i].key;
        if (key.type != Type::kString || key.string.find('\0') != std::string::npos)
        {
            fail(locator, "expected string field keys without NUL");
        }
        for (size_t j = 0; j < i; ++j)
        {
            if (table.entries[j].key.string == key.string)
            {
                fail(locator, "field " + key.string + ": duplicate field");
            }
        }
    }
}

class RulesHost final : public IModScriptHost
{
public:
    RulesHost()
    {
        for (const auto& schema : schemas)
        {
            contracts_[0].domains.emplace_back(schema.kind);
        }
    }

    std::span<const ModScriptContract> contracts() const override
    {
        return contracts_;
    }

    ModScriptPublishResult Publish(const ModScriptPublishRequest& request) noexcept override
    {
        ModScriptPublishResult fallback;
        fallback.stage = ModScriptStage::kPublish;
        try
        {
            // Prepare the exception diagnostic before any registry commit.
            fallback.message              = "host preparation failed; no rules from this bundle published";
            auto                   bundle = Decode(request);
            ModScriptPublishResult success;
            success.published = true;
            const auto result = PublishRulesBundle(bundle);
            if (result.published)
            {
                // Only noexcept destruction and moves follow the registry swaps.
                return success;
            }
            std::string reason;
            if (result.nativeResult == -12)
            {
                reason = "conflicting rule identity; ";
            }
            else if (result.nativeResult == -14)
            {
                reason = "integration unavailable; ";
            }
            fail("rules[" + std::to_string(result.bundleIndex) + "] " + result.ruleId,
                 reason + "native result " + std::to_string(result.nativeResult) + "; no rules from this bundle published",
                 ModScriptStage::kPublish);
        }
        catch (ModScriptPublishResult& failure)
        {
            return std::move(failure);
        }
        catch (...)
        {
            return fallback;
        }
    }

    bool supports_replacement() const noexcept override
    {
        return true;
    }

    // Withdraws this host's Lua rules for a Standard Rules game, or republishes
    // the latest selection. Callers hold the rule boundary.
    void SetSuspended(bool suspend) noexcept
    {
        if (suspend == suspended_)
            return;
        if (suspend)
            Suspend();
        else
            Resume();
    }

    std::unique_ptr<ModScriptReplacement> PrepareReplacement(std::span<const ModScriptPublishRequest> requests, ModScriptPublishResult& result) noexcept override
    {
        result       = {};
        result.stage = ModScriptStage::kPublish;
        try
        {
            result.message   = "loadout preparation failed; active rules unchanged";
            auto replacement = std::make_unique<Replacement>(*this);
            if (!gameplay_session::RuleReplacementAllowed())
            {
                result.stage   = ModScriptStage::kSupport;
                result.message = "Leave the multiplayer game before changing mods";
                return nullptr;
            }
            for (const auto& request : requests)
            {
                auto decoded = Decode(request);
                for (auto& rule : decoded.rules)
                    replacement->next.rules.push_back(std::move(rule));
            }
            PublishResult native{};
            replacement->prepared = PrepareRulesBundle(replacement->next, owned_, native);
            if (!replacement->prepared)
            {
                result.message = "rules[" + std::to_string(native.bundleIndex) + "] " + native.ruleId + ": native result " + std::to_string(native.nativeResult) + "; active rules unchanged";
                return nullptr;
            }
            if (suspended_)
            {
                // Validated here and published when the suspension ends.
                replacement->prepared.reset();
                replacement->deferred = true;
            }
            result.message.clear();
            result.published = true;
            return replacement;
        }
        catch (ModScriptPublishResult& failure)
        {
            result = std::move(failure);
        }
        catch (...)
        {
        }
        return nullptr;
    }

private:
    struct Replacement final : ModScriptReplacement
    {
        explicit Replacement(RulesHost& owner)
        : boundary(gameplay_session::LockRuleBoundary())
        , owner(owner)
        {
        }

        // Keep the shared boundary through SDK metadata publication and its callback.
        std::unique_lock<std::recursive_mutex> boundary;
        RulesHost&                             owner;
        RulesBundle                            next;
        std::unique_ptr<PreparedRulesBundle>   prepared;
        bool                                   deferred = false;

        void Commit() noexcept override
        {
            if (deferred)
            {
                owner.held_.rules.swap(next.rules);
                deferred = false;
                Notify("Mods paused", "Standard Rules keeps this Game of the Week unmodded. Your mod selection applies to your next game.");
                return;
            }
            if (!prepared)
                return;
            prepared->Commit();
            owner.owned_.rules.swap(next.rules);
            prepared.reset();
        }
    };

    // Posting must not fail a commit. A lost toast only hides the explanation.
    static void Notify(const char* title, const char* message) noexcept
    {
        try
        {
            rex::ui::PostNotification(title, message);
        }
        catch (...)
        {
        }
    }

    void Suspend() noexcept
    {
        const size_t count = owned_.rules.size();
        try
        {
            if (count != 0)
            {
                const RulesBundle none;
                PublishResult     native{};
                const auto        prepared = PrepareRulesBundle(none, owned_, native);
                if (!prepared)
                {
                    REXLOG_ERROR("Mod rules: suspension failed, rules stay published (native result {})", native.nativeResult);
                    return;
                }
                prepared->Commit();
            }
            held_.rules.swap(owned_.rules);
            suspended_ = true;
            REXLOG_INFO("Mod rules: suspended for Standard Rules Game of the Week (rules={})", count);
        }
        catch (...)
        {
            REXLOG_ERROR("Mod rules: suspension failed, rules stay published");
        }
    }

    void Resume() noexcept
    {
        const size_t count    = held_.rules.size();
        bool         restored = true;
        try
        {
            if (count != 0)
            {
                PublishResult native{};
                const auto    prepared = PrepareRulesBundle(held_, owned_, native);
                if (prepared)
                {
                    prepared->Commit();
                    owned_.rules.swap(held_.rules);
                }
                else
                {
                    restored = false;
                    REXLOG_ERROR("Mod rules: restore failed (native result {})", native.nativeResult);
                }
            }
        }
        catch (...)
        {
            restored = false;
            REXLOG_ERROR("Mod rules: restore failed");
        }
        held_.rules.clear();
        suspended_ = false;
        if (restored)
            REXLOG_INFO("Mod rules: restored (rules={})", count);
        else
        {
            // The accepted digest no longer describes the effective rules.
            host_settings::InvalidateLocalModSnapshot();
            Notify("Mods not restored", "Mod rules could not be restored. Press F2 to open Mods and apply your mods again.");
        }
    }

    RulesBundle owned_;
    RulesBundle held_;
    bool        suspended_ = false;

    static RulesBundle Decode(const ModScriptPublishRequest& request)
    {
        if (request.api != "rerevved.rules" || request.api_version != 1)
        {
            fail("contract", "expected rerevved.rules version 1", ModScriptStage::kSupport);
        }
        const auto& root = request.value;
        checkTable(root, "root");
        for (const auto& entry : root.entries)
        {
            if (entry.key.string != "provider_id" && entry.key.string != "rules")
            {
                fail("root", "field " + entry.key.string + ": unknown field");
            }
        }
        const auto provider = stringField(root, "provider_id", "root");
        checkId(provider, "root", "provider_id");
        const auto& rules = field(root, "rules", "root");
        if (rules.type != Type::kTable || rules.entries.empty() || rules.entries.size() > 256)
        {
            fail("rules", "expected dense array of 1..256 records");
        }
        RulesBundle bundle;
        bundle.rules.reserve(rules.entries.size());
        std::vector<EffectRequest> effects;
        for (size_t i = 0; i < rules.entries.size(); ++i)
        {
            std::string locator = "rules[" + std::to_string(i + 1) + "]";
            const auto& entry   = rules.entries[i];
            if (entry.key.type != Type::kInteger || entry.key.integer != static_cast<int64_t>(i + 1))
            {
                fail(locator, "expected dense integer keys 1..n");
            }
            const auto& record = entry.value;
            checkTable(record, locator);
            const auto id = stringField(record, "id", locator);
            checkId(id, locator, "id");
            locator += " " + std::string(id);
            const auto kind   = stringField(record, "kind", locator);
            const auto schema = std::find_if(std::begin(schemas), std::end(schemas), [&](const auto& item)
                                             {
                                                 return item.kind == kind;
                                             });
            if (schema == std::end(schemas))
            {
                fail(locator, "field kind: unsupported kind " + std::string(kind), ModScriptStage::kSupport);
            }
            if (std::find(request.declared_domains.begin(), request.declared_domains.end(), kind) == request.declared_domains.end())
            {
                fail(locator, "field kind: domain not declared in requires");
            }
            std::initializer_list<std::string_view> textFields;
            if (kind == "nation_select_text")
            {
                const auto surface = stringField(record, "surface", locator);
                if (surface == "unique_unit")
                {
                    textFields = unitTextFields;
                }
                else if (surface == "era_ability")
                {
                    textFields = eraTextFields;
                }
                else
                {
                    fail(locator, "field surface: invalid token");
                }
            }
            // Only a percent effect names its target, so `against` is optional; so is a Crossbow Archer `body`.
            const bool upgradeKind  = kind == "naval_air_upgrade";
            const bool crossbowKind = kind == "crossbow_archer_unit";
            const bool rankKind     = kind == "naval_air_rank";
            for (const auto& item : record.entries)
            {
                const auto& name = item.key.string;
                if (name != "id" && name != "kind" && !(upgradeKind && name == "against") && !(crossbowKind && name == "body") && !(rankKind && name == "classes") &&
                    std::find(schema->fields.begin(), schema->fields.end(), name) == schema->fields.end() &&
                    std::find(textFields.begin(), textFields.end(), name) == textFields.end())
                {
                    fail(locator, "field " + name + ": unknown field");
                }
            }
            const auto unitList = [&](std::string_view name)
            {
                return unitListField(record, kind, name, name == "detectors" ? 0 : 1, rankKind ? 2 : kind == "unit_stealth" ? 14
                                                                                                                            : 12,
                                     locator);
            };
            const bool bonusKind = kind.starts_with("civilization_");
            const auto validate  = [&](std::string_view name)
            {
                if (name == "value" || name == "percentage_delta" || name == "amount" || name == "slot" || name == "attack" || name == "defense" || name == "production" || name == "movement")
                {
                    const auto number = integerField(record, name, locator);
                    if (bonusKind)
                    {
                        const bool    delta = name == "percentage_delta";
                        const int32_t low   = delta ? civilization_bonus::kMinPercentageDelta : civilization_bonus::kMinValue;
                        const int32_t high  = delta ? civilization_bonus::kMaxPercentageDelta : civilization_bonus::kMaxValue;
                        if (number < low || number > high)
                        {
                            fail(locator, "field " + std::string(name) + ": expected integer from " + std::to_string(low) + " to " + std::to_string(high));
                        }
                    }
                }
                else if (name == "units" || name == "detectors" || name == "classes")
                {
                    unitList(name);
                }
                else
                {
                    const auto value    = name == "upgrades" ? upgradeField(record, locator) : stringField(record, name, locator);
                    const bool freeText = name == "text" || name == "body" || (upgradeKind && (name == "name" || name == "moniker" || name == "description"));
                    if (!freeText && !IsContractToken(kind, name, value))
                    {
                        if (bonusKind && name == "civilization")
                        {
                            fail(locator, "field civilization: expected a civilization package ID of 1 to 63 lowercase letters, digits and single hyphens, with no hyphen at either end");
                        }
                        const auto supported = SupportedRuleParameterValues(kind, name);
                        fail(locator, "field " + std::string(name) + (supported.empty() ? ": invalid token" : ": unsupported value; supported values: " + supported));
                    }
                }
            };
            for (const auto name : schema->fields)
                validate(name);
            for (const auto name : textFields)
                validate(name);
            const bool hasAgainst = upgradeKind && std::any_of(record.entries.begin(), record.entries.end(), [](const auto& item)
                                                               {
                                                                   return item.key.string == "against";
                                                               });
            if (hasAgainst)
                validate("against");
            const bool hasBody = crossbowKind && std::any_of(record.entries.begin(), record.entries.end(), [](const auto& item)
                                                             {
                                                                 return item.key.string == "body";
                                                             });
            if (hasBody)
                validate("body");
            const bool hasClasses = rankKind && std::any_of(record.entries.begin(), record.entries.end(), [](const auto& item)
                                                            {
                                                                return item.key.string == "classes";
                                                            });
            if (hasClasses)
                validate("classes");
            const auto s = [&](std::string_view name)
            {
                return stringField(record, name, locator);
            };
            const auto n = [&](std::string_view name)
            {
                return integerField(record, name, locator);
            };
            const auto unit = [&]()
            {
                return UnitSelectors{ s("civilization"), s("base_unit_type"), s("identity") };
            };
            const RuleIdentity ids{ provider, id };
            NativeRequest      mapped;
            int32_t            status = 0;
            switch (schema - std::begin(schemas))
            {
                case 0:
                    status = BuildTerrainYieldRule(ids, s("terrain"), s("component"), s("operation"), n("value"), mapped.emplace<TerrainYieldRule>());
                    break;
                case 1:
                    status = BuildUnitCombatRule(ids, unit(), s("terrain"), s("property"), n("percentage_delta"), mapped.emplace<UnitCombatRule>());
                    break;
                case 2:
                    status = BuildUniqueUnitScalarRule(ids, unit(), s("property"), s("operation"), n("value"), mapped.emplace<UniqueUnitScalarRule>());
                    break;
                case 3:
                    status = BuildUnitMovementRule(ids, unit(), n("value"), mapped.emplace<UnitMovementRule>());
                    break;
                case 4:
                    status = BuildUnitEffectRule(ids, unit(), s("effect"), mapped.emplace<UnitEffectRule>());
                    break;
                case 5:
                    status = BuildUnitProductionCostRule(ids, unit(), n("percentage_delta"), mapped.emplace<UnitProductionCostRule>());
                    break;
                case 6:
                    status = BuildEraTechnologyAbility(ids, s("civilization"), s("unlock_era"), s("technology"), mapped.emplace<EraAbilityReplacement>());
                    break;
                case 7:
                {
                    const auto text = s("text");
                    if (text.empty() || text.size() > 255 || !std::all_of(text.begin(), text.end(), [](unsigned char c)
                                                                          {
                                                                              return c >= 32 && c <= 126;
                                                                          }))
                    {
                        fail(locator, "field text: expected 1..255 printable ASCII bytes");
                    }
                    TextSelectors selectors{};
                    selectors.surface      = s("surface");
                    selectors.civilization = s("civilization");
                    if (selectors.surface == "unique_unit")
                    {
                        selectors.baseUnitType = s("base_unit_type");
                        selectors.identity     = s("identity");
                        selectors.displayForm  = s("display_form");
                    }
                    else
                    {
                        selectors.unlockEra = s("unlock_era");
                        selectors.ability   = s("ability");
                    }
                    status = BuildNationSelectTextRule(ids, selectors, text, mapped.emplace<NationSelectTextRule>());
                    break;
                }
                case 8:
                {
                    // The support check also receives effect records. The bundle publishes them with the other rules.
                    const auto effect  = MapRuleParameters(kind, { { "civilization", s("civilization") }, { "building", s("building") }, { "yield", s("yield") } });
                    const auto request = effectRequest<BuildingEffectRuleV2>(provider, id, effect, n("amount"));
                    effects.push_back({ locator, request });
                    mapped.emplace<BuildingEffectRuleV2>(request);
                    break;
                }
                case 9:
                {
                    const auto effect  = MapRuleParameters(kind, { { "wonder", s("wonder") }, { "technology", s("technology") } });
                    const auto request = effectRequest<WonderEffectRuleV2>(provider, id, effect, 0);
                    effects.push_back({ locator, request });
                    mapped.emplace<WonderEffectRuleV2>(request);
                    break;
                }
                case 10:
                {
                    const auto enable = MapRuleParameters(kind, { { "unit", s("unit") }, { "upgrades", upgradeField(record, locator) } });
                    if (enable == 0)
                        fail(locator, "unsupported unit and upgrades combination");
                    status = BuildCityFoundingUnitRule(ids, true, mapped.emplace<city_founding_unit::Rule>());
                    break;
                }
                case 11:
                    status = BuildNavalCityAttackRule(ids, mapped.emplace<naval_city_attack::Rule>());
                    break;
                case 12:
                {
                    const auto units = unitList("units");
                    status           = BuildShoreShipAttackRule(ids, units, mapped.emplace<shore_ship_attack::Rule>());
                    break;
                }
                case 13:
                {
                    const auto units     = unitList("units");
                    const auto detectors = unitList("detectors");
                    const auto movement  = n("movement");
                    if (movement < 0 || movement > unit_stealth::kMaxMovement)
                    {
                        fail(locator, "field movement: expected integer 0 to 3");
                    }
                    status = BuildUnitStealthRule(ids, units, detectors, movement, mapped.emplace<unit_stealth::Rule>());
                    break;
                }
                case 14:
                {
                    const auto classes = hasClasses ? unitList("classes") : std::vector<std::string_view>{};
                    status             = BuildNavalAirRankRule(ids, classes, mapped.emplace<naval_air_rank::Rule>());
                    break;
                }
                case 15:
                {
                    const UpgradeFields fields{ s("class"), s("icon"), s("effect"), hasAgainst ? s("against") : std::string_view{}, s("name"), s("moniker"), s("description"), n("slot"), n("amount") };
                    const char*         reason = nullptr;
                    status                     = BuildNavalAirUpgradeRule(ids, fields, mapped.emplace<naval_air_upgrade::Rule>(), &reason);
                    if (status != 0 && reason)
                    {
                        fail(locator, "field " + std::string(reason));
                    }
                    break;
                }
                case 16:
                    if (!unit_body_names::IsBodyNameValid(s("body")))
                    {
                        fail(locator, "field body: expected letters, digits and underscores followed by .xml, at most 63 characters");
                    }
                    status = BuildUnitBodyRule(ids, s("identity"), s("body"), mapped.emplace<unit_body_names::Rule>());
                    break;
                case 17:
                {
                    const int32_t attack     = n("attack");
                    const int32_t defense    = n("defense");
                    const int32_t production = n("production");
                    if (attack < 0 || attack > crossbow_archer_unit::kMaximumStrength)
                        fail(locator, "field attack: expected 0 to 127");
                    if (defense < 0 || defense > crossbow_archer_unit::kMaximumStrength)
                        fail(locator, "field defense: expected 0 to 127");
                    if (production < crossbow_archer_unit::kMinimumProduction || production > crossbow_archer_unit::kMaximumProduction || production % crossbow_archer_unit::kProductionStep != 0)
                        fail(locator, "field production: expected a multiple of 5 from 5 to 635");
                    const std::string_view body = hasBody ? s("body") : std::string_view{};
                    if (hasBody && !unit_body_names::IsBodyNameValid(body))
                        fail(locator, "field body: expected letters, digits and underscores followed by .xml, at most 63 characters");
                    status = BuildCrossbowArcherUnitRule(ids, attack, defense, production, body, mapped.emplace<crossbow_archer_unit::Rule>());
                    break;
                }
                case 18:
                    status = BuildEraUnitAbility(ids, s("civilization"), s("unlock_era"), s("ability"), mapped.emplace<EraAbilityReplacement>());
                    break;
                case 19:
                    status = BuildBuildingVeteranRule(ids, s("building"), s("class"), mapped.emplace<building_veteran::Rule>());
                    break;
                case 20:
                    status = BuildCivilizationBonusRule(ids, kind, { .civilization = s("civilization"), .building = s("building") }, 0, mapped.emplace<civilization_bonus::Rule>());
                    break;
                case 21:
                    status = BuildCivilizationBonusRule(ids, kind, { .civilization = s("civilization"), .unlockEra = s("unlock_era"), .terrain = s("terrain"), .component = s("component"), .operation = s("operation") }, n("value"), mapped.emplace<civilization_bonus::Rule>());
                    break;
                case 22:
                    status = BuildCivilizationBonusRule(ids, kind, { .civilization = s("civilization"), .unlockEra = s("unlock_era"), .building = s("building") }, n("percentage_delta"), mapped.emplace<civilization_bonus::Rule>());
                    break;
                case 23:
                    status = BuildCivilizationBonusRule(ids, kind, { .civilization = s("civilization"), .unlockEra = s("unlock_era"), .operation = s("operation"), .unit = s("unit"), .property = s("property") }, n("value"), mapped.emplace<civilization_bonus::Rule>());
                    break;
                case 24:
                    status = BuildCivilizationBonusRule(ids, kind, { .civilization = s("civilization"), .unlockEra = s("unlock_era"), .technology = s("technology") }, 0, mapped.emplace<civilization_bonus::Rule>());
                    break;
            }
            if (status != 0)
            {
                fail(locator, "invalid selector combination or value; native result " + std::to_string(status));
            }
            bundle.rules.push_back({ i + 1, std::move(mapped) });
        }
        // Check each requested domain before any registry publication.
        BuildingEffectSupportV2 buildingSupport{};
        WonderEffectSupportV2   wonderSupport{};
        int32_t                 buildingStatus = 0;
        int32_t                 wonderStatus   = 0;
        const auto              hasBuilding    = std::any_of(effects.begin(), effects.end(), [](const auto& entry)
                                                             {
                                                 return std::holds_alternative<BuildingEffectRuleV2>(entry.rule);
                                                             });
        const auto              hasWonder      = std::any_of(effects.begin(), effects.end(), [](const auto& entry)
                                                             {
                                               return std::holds_alternative<WonderEffectRuleV2>(entry.rule);
                                                             });
        if (hasBuilding)
        {
            buildingStatus = GetBuildingEffectSupportV2(&buildingSupport, sizeof(buildingSupport));
        }
        if (hasWonder)
        {
            wonderStatus = GetWonderEffectSupportV2(&wonderSupport, sizeof(wonderSupport));
        }
#ifdef RULES_BUNDLE_TESTING
        for (const auto& entry : effects)
        {
            if (const auto* rule = std::get_if<BuildingEffectRuleV2>(&entry.rule); rule && observeBuildingEffect)
                observeBuildingEffect(*rule);
            if (const auto* rule = std::get_if<WonderEffectRuleV2>(&entry.rule); rule && observeWonderEffect)
                observeWonderEffect(*rule);
        }
#endif
        for (const auto& entry : effects)
        {
            const bool        building  = std::holds_alternative<BuildingEffectRuleV2>(entry.rule);
            const auto        status    = building ? buildingStatus : wonderStatus;
            const bool        available = building ? buildingSupport.runtimeAvailable != 0 : wonderSupport.runtimeAvailable != 0;
            const std::string domain    = building ? "Building Effect Rules" : "Wonder Effect Rules";
            if (status != 0)
            {
                fail(entry.locator, domain + " support query failed; no rules from this bundle published", ModScriptStage::kSupport);
            }
            if (!available)
            {
                fail(entry.locator, domain + " runtime integration unavailable; no rules from this bundle published", ModScriptStage::kSupport);
            }
        }
        return bundle;
    }

    static constexpr std::initializer_list<std::string_view> unitTextFields{ "base_unit_type", "identity", "display_form" };
    static constexpr std::initializer_list<std::string_view> eraTextFields{ "unlock_era", "ability" };
    std::array<ModScriptContract, 1>                         contracts_{ ModScriptContract{ "rerevved.rules", 1, {} } };
};

// The newest host receives suspension for the game. The title creates one host.
std::mutex               activeHostMutex;
std::weak_ptr<RulesHost> activeHost;

} // namespace

#ifdef RULES_BUNDLE_TESTING
void ObserveEffectRequestsForTests(void (*building)(const BuildingEffectRuleV2&),
                                   void (*wonder)(const WonderEffectRuleV2&)) noexcept
{
    observeBuildingEffect = building;
    observeWonderEffect   = wonder;
}
#endif

std::shared_ptr<rex::system::IModScriptHost> CreateModScriptRulesHost()
{
    auto host = std::make_shared<RulesHost>();
    {
        std::lock_guard lock(activeHostMutex);
        activeHost = host;
    }
    return host;
}

void SuspendModRulesForGame(bool suspend) noexcept
try
{
    std::shared_ptr<RulesHost> host;
    {
        std::lock_guard lock(activeHostMutex);
        host = activeHost.lock();
    }
    if (!host)
        return;
    const auto boundary = gameplay_session::LockRuleBoundary();
    host->SetSuspended(suspend);
}
catch (...)
{
    // No exception may escape a guest setup or load boundary.
}

} // namespace rerevved
