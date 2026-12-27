#include "building_veteran_rules.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace rerevved::building_veteran
{
namespace
{

std::shared_mutex registryMutex;
std::vector<Rule> registry;
// Ship bits in the low word and plane bits in the high word, so a hook reads both at once.
std::atomic<uint64_t> effectiveMasks{ 0 };

bool validId(const char (&id)[64])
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

bool sameKey(const Rule& left, const Rule& right)
{
    return std::strcmp(left.providerId, right.providerId) == 0 && std::strcmp(left.ruleId, right.ruleId) == 0;
}

bool keyLess(const Rule& left, const Rule& right)
{
    const int provider = std::strcmp(left.providerId, right.providerId);
    return provider < 0 || (provider == 0 && std::strcmp(left.ruleId, right.ruleId) < 0);
}

} // namespace

bool IsEnabled() noexcept
{
    return effectiveMasks.load(std::memory_order_acquire) != 0;
}

Masks EffectiveMasks() noexcept
{
    const uint64_t packed = effectiveMasks.load(std::memory_order_acquire);
    return { static_cast<uint32_t>(packed), static_cast<uint32_t>(packed >> 32) };
}

size_t RuleCount()
{
    std::shared_lock lock(registryMutex);
    return registry.size();
}

int32_t NormalizeRequest(const Rule* rule, Rule& normalized) noexcept
{
    if (!rule || rule->structSize < sizeof(Rule) || !validId(rule->providerId) || !validId(rule->ruleId) ||
        rule->buildingMask == 0 || (rule->buildingMask & ~kSupportedBuildingMask) != 0 ||
        (rule->classMask != kClassShip && rule->classMask != kClassPlane))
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
    for (auto* id : { normalized.providerId, normalized.ruleId })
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
    if (checkpoint)
    {
        checkpoint();
    }
    candidate = registry;
    // Only the preceding Lua transaction's exact owned records may be removed.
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
        failingOffset        = i;
        const auto duplicate = std::find_if(candidate.begin(), candidate.end(), [&](const auto& existing)
                                            {
                                                return sameKey(existing, requests[i]);
                                            });
        if (duplicate != candidate.end())
        {
            if ((exclusive && static_cast<size_t>(duplicate - candidate.begin()) < retainedCount) || std::memcmp(&*duplicate, &requests[i], sizeof(Rule)) != 0)
            {
                return kConflict;
            }
            continue;
        }
        if (checkpoint)
        {
            checkpoint();
        }
        candidate.push_back(requests[i]);
    }
    if (checkpoint)
    {
        checkpoint();
    }
    std::sort(candidate.begin(), candidate.end(), keyLess);
    return 0;
}

void CommitCandidate(std::vector<Rule>& candidate) noexcept
{
    registry.swap(candidate);
    uint32_t ship  = 0;
    uint32_t plane = 0;
    for (const auto& rule : registry)
    {
        (rule.classMask == kClassShip ? ship : plane) |= rule.buildingMask;
    }
    effectiveMasks.store((uint64_t{ plane } << 32) | ship, std::memory_order_release);
}

void ResetForTests()
{
    std::unique_lock lock(registryMutex);
    registry.clear();
    effectiveMasks.store(0, std::memory_order_release);
}

int32_t VeteranRank(Masks masks, int32_t type, uint32_t buildingWord, int32_t nativeRank) noexcept
{
    if (nativeRank >= kVeteranRank)
    {
        return nativeRank;
    }
    const uint32_t classes = naval_air_rank::ClassMaskOfType(type);
    const uint32_t wanted  = classes == kClassShip ? masks.ship : classes == kClassPlane ? masks.plane
                                                                                         : 0;
    return (buildingWord & wanted) != 0 ? kVeteranRank : nativeRank;
}

} // namespace rerevved::building_veteran
