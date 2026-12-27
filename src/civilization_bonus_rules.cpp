#include "civilization_bonus_rules.h"

#include "custom_civilization_probe.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <string>

namespace rerevved::civilization_bonus
{
namespace
{

namespace probe = custom_civilization_probe;

std::shared_mutex        registryMutex;
std::vector<Rule>        registry;
std::vector<std::string> loadedPackages;

struct LiveSet
{
    std::array<Live, custom_civilization::kMaxCustomCivilizations> slots;
};

const std::shared_ptr<const LiveSet> kEmpty = std::make_shared<const LiveSet>();
std::shared_ptr<const LiveSet>       pending;

// Apple libc++ lacks atomic<shared_ptr>. Keep readers independent of registry updates.
std::mutex                     snapshotMutex;
std::shared_ptr<const LiveSet> published = kEmpty;

void publish(std::shared_ptr<const LiveSet> next) noexcept
{
    std::lock_guard lock(snapshotMutex);
    published.swap(next);
}

bool validRuleId(const char (&id)[64]) noexcept
{
    if (!std::memchr(id, '\0', sizeof(id)) || !id[0])
    {
        return false;
    }
    const auto alnum = [](char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    return alnum(id[0]) && std::all_of(id, id + std::strlen(id), [&](char c)
                                       {
                                           return alnum(c) || c == '.' || c == '_' || c == '-';
                                       });
}

bool validPackage(const char (&id)[64]) noexcept
{
    return std::memchr(id, '\0', sizeof(id)) && IsPackageId(id);
}

bool validEra(int32_t era) noexcept
{
    return era >= probe::kEraAncient && era <= probe::kEraModern;
}

bool inRange(int32_t value, int32_t low, int32_t high) noexcept
{
    return value >= low && value <= high;
}

bool validPayload(const Rule& rule) noexcept
{
    const bool plain = rule.attribute == 0 && rule.operation == 0 && rule.value == 0;
    switch (rule.kind)
    {
        case Kind::StartingBuilding:
            return rule.unlockEra == 0 && inRange(rule.target, 0, kBuildingBits - 1) && plain;
        case Kind::TerrainYield:
            return validEra(rule.unlockEra) && rule.target >= 0 && (rule.attribute == kComponentFood || rule.attribute == kComponentProduction) &&
                   rule.operation == kOperationAdd && inRange(rule.value, kMinValue, kMaxValue);
        case Kind::BuildingCost:
            return validEra(rule.unlockEra) && rule.target >= 0 && rule.attribute == 0 && rule.operation == 0 &&
                   inRange(rule.value, kMinPercentageDelta, kMaxPercentageDelta);
        case Kind::UnitScalar:
            return validEra(rule.unlockEra) && rule.target >= 0 && (rule.attribute == kPropertyDefense || rule.attribute == kPropertyAttack) &&
                   rule.operation == kOperationAdd && inRange(rule.value, kMinValue, kMaxValue);
        case Kind::Technology:
            return validEra(rule.unlockEra) && rule.target >= 0 && plain;
    }
    return false;
}

bool sameKey(const Rule& left, const Rule& right) noexcept
{
    return std::strcmp(left.providerId, right.providerId) == 0 && std::strcmp(left.ruleId, right.ruleId) == 0;
}

bool keyLess(const Rule& left, const Rule& right) noexcept
{
    const int provider = std::strcmp(left.providerId, right.providerId);
    return provider < 0 || (provider == 0 && std::strcmp(left.ruleId, right.ruleId) < 0);
}

std::shared_ptr<const LiveSet> resolve(std::span<const Rule> rules, std::span<const std::string> packages)
{
    auto resolved = std::make_shared<LiveSet>();
    for (size_t slot = 0; slot < packages.size() && slot < resolved->slots.size(); ++slot)
    {
        if (packages[slot].empty())
        {
            continue;
        }
        Live& live = resolved->slots[slot];
        for (const auto& rule : rules)
        {
            if (std::string_view(rule.civilization) != packages[slot])
            {
                continue;
            }
            const Live::Entry entry{ rule.unlockEra, rule.target, rule.attribute, rule.value };
            switch (rule.kind)
            {
                case Kind::StartingBuilding:
                    if (std::find(live.startingBuildings.begin(), live.startingBuildings.end(), rule.target) == live.startingBuildings.end())
                    {
                        live.startingBuildings.push_back(rule.target);
                    }
                    break;
                case Kind::TerrainYield:
                    live.yields.push_back(entry);
                    break;
                case Kind::BuildingCost:
                    live.costs.push_back(entry);
                    break;
                case Kind::UnitScalar:
                    live.scalars.push_back(entry);
                    break;
                case Kind::Technology:
                    live.technologies.push_back(entry);
                    break;
            }
        }
    }
    return resolved;
}

int32_t addMatching(const std::vector<Live::Entry>& entries, int32_t era, int32_t target, int32_t attribute, int32_t value) noexcept
{
    uint32_t sum = static_cast<uint32_t>(value);
    for (const auto& entry : entries)
    {
        if (entry.target == target && entry.attribute == attribute && EraReaches(era, entry.unlockEra))
        {
            sum += static_cast<uint32_t>(entry.value);
        }
    }
    return static_cast<int32_t>(sum);
}

} // namespace

bool IsPackageId(std::string_view id) noexcept
{
    if (id.empty() || id.size() > 63 || id.front() == '-' || id.back() == '-' || id.find("--") != std::string_view::npos)
    {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](char c)
                       {
                           return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
                       });
}

bool EraReaches(int32_t era, int32_t unlockEra) noexcept
{
    return std::max(era, probe::kEraAncient) >= unlockEra;
}

size_t RuleCount()
{
    std::shared_lock lock(registryMutex);
    return registry.size();
}

int32_t NormalizeRequest(const Rule* rule, Rule& normalized) noexcept
{
    if (!rule || rule->structSize < sizeof(Rule) || !validRuleId(rule->providerId) || !validRuleId(rule->ruleId) ||
        !validPackage(rule->civilization) || !validPayload(*rule))
    {
        return kInvalidArgument;
    }
    for (const int32_t value : rule->reserved)
    {
        if (value != 0)
        {
            return kInvalidArgument;
        }
    }
    normalized            = *rule;
    normalized.structSize = sizeof(Rule);
    for (auto* id : { normalized.providerId, normalized.ruleId, normalized.civilization })
    {
        const size_t length = std::strlen(id);
        std::memset(id + length + 1, 0, 63 - length);
    }
    return 0;
}

std::unique_lock<std::shared_mutex> AcquirePublicationLock()
{
    return std::unique_lock(registryMutex);
}

int32_t BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)(), std::span<const Rule> removed, bool exclusive)
{
    failingOffset = 0;
    pending.reset();
    if (checkpoint)
    {
        checkpoint();
    }
    candidate = registry;
    std::erase_if(candidate, [&](const auto& existing)
                  {
                      return std::any_of(removed.begin(), removed.end(), [&](const auto& owned)
                                         {
                                             return std::memcmp(&existing, &owned, sizeof(owned)) == 0;
                                         });
                  });
    const size_t retainedCount = candidate.size();
    for (size_t i = 0; i < requests.size(); ++i)
    {
        failingOffset          = i;
        const auto& normalized = requests[i];
        const auto  duplicate  = std::find_if(candidate.begin(), candidate.end(), [&](const auto& existing)
                                              {
                                                return sameKey(existing, normalized);
                                              });
        if (duplicate != candidate.end())
        {
            if ((exclusive && static_cast<size_t>(duplicate - candidate.begin()) < retainedCount) || std::memcmp(&*duplicate, &normalized, sizeof(normalized)) != 0)
            {
                return kConflict;
            }
            continue;
        }
        if (checkpoint)
        {
            checkpoint();
        }
        candidate.push_back(normalized);
    }
    if (checkpoint)
    {
        checkpoint();
    }
    std::sort(candidate.begin(), candidate.end(), keyLess);
    if (checkpoint)
    {
        checkpoint();
    }
    pending = resolve(candidate, loadedPackages);
    return 0;
}

void CommitCandidate(std::vector<Rule>& candidate) noexcept
{
    registry.swap(candidate);
    publish(pending ? std::move(pending) : kEmpty);
    pending.reset();
}

void ResetForTests()
{
    std::unique_lock lock(registryMutex);
    registry.clear();
    loadedPackages.clear();
    pending.reset();
    publish(kEmpty);
}

void SetLoadedPackages(std::span<const std::string_view> packageIds) noexcept
{
    std::unique_lock lock(registryMutex);
    try
    {
        loadedPackages.clear();
        for (const std::string_view id : packageIds.first(std::min(packageIds.size(), custom_civilization::kMaxCustomCivilizations)))
        {
            loadedPackages.emplace_back(id);
        }
        publish(resolve(registry, loadedPackages));
    }
    catch (...)
    {
        loadedPackages.clear();
        publish(kEmpty);
    }
}

std::shared_ptr<const Live> Current(size_t slot) noexcept
{
    std::lock_guard lock(snapshotMutex);
    if (slot >= published->slots.size())
    {
        return { kEmpty, &kEmpty->slots[0] };
    }
    return { published, &published->slots[slot] };
}

int32_t Live::TerrainYield(int32_t era, int32_t terrain, int32_t component, int32_t value) const noexcept
{
    return addMatching(yields, era, terrain, component, value);
}

int32_t Live::BuildingCost(int32_t era, int32_t building, int32_t cost) const noexcept
{
    int64_t delta   = 0;
    bool    matched = false;
    for (const auto& entry : costs)
    {
        if (entry.target == building && EraReaches(era, entry.unlockEra))
        {
            delta += entry.value;
            matched = true;
        }
    }
    if (!matched)
    {
        return cost;
    }
    delta = std::max<int64_t>(delta, kMinPercentageDelta);
    return static_cast<int32_t>(cost + (int64_t{ cost } * delta) / 100);
}

int32_t Live::UnitScalar(int32_t era, int32_t unit, int32_t property, int32_t value) const noexcept
{
    return addMatching(scalars, era, unit, property, value);
}

} // namespace rerevved::civilization_bonus
