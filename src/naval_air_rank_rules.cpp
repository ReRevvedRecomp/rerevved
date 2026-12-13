#include "naval_air_rank_rules.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace rerevved::naval_air_rank
{
namespace
{

std::shared_mutex     registryMutex;
std::vector<Rule>     registry;
std::atomic<uint32_t> publishedClasses{ 0 };

constexpr uint32_t kBlockingFlags = 0x6;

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
    return publishedClasses.load(std::memory_order_acquire) != 0;
}

uint32_t EnabledClasses() noexcept
{
    return publishedClasses.load(std::memory_order_acquire);
}

size_t RuleCount()
{
    std::shared_lock lock(registryMutex);
    return registry.size();
}

int32_t NormalizeRequest(const Rule* rule, Rule& normalized) noexcept
{
    if (!rule || rule->structSize < sizeof(Rule) || !validId(rule->providerId) || !validId(rule->ruleId))
    {
        return kInvalidArgument;
    }
    if (rule->classMask < 0 || rule->classMask > kClassAll)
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
    if (normalized.classMask == 0)
    {
        normalized.classMask = kClassAll;
    }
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
    uint32_t classes = 0;
    for (const auto& rule : registry)
    {
        classes |= static_cast<uint32_t>(rule.classMask);
    }
    publishedClasses.store(classes, std::memory_order_release);
}

void ResetForTests()
{
    std::unique_lock lock(registryMutex);
    registry.clear();
    publishedClasses.store(0, std::memory_order_release);
}

bool RankEligibleType(int32_t type) noexcept
{
    return (type >= 19 && type <= 23) || type == 25 || type == 26;
}

uint32_t ClassMaskOfType(int32_t type) noexcept
{
    if (type >= 19 && type <= 23)
    {
        return kClassShip;
    }
    return type == 25 || type == 26 ? kClassPlane : 0;
}

uint32_t RankGateFlags(uint32_t classes, int32_t type, uint32_t nativeFlags) noexcept
{
    return (classes & ClassMaskOfType(type)) ? 0 : nativeFlags & kBlockingFlags;
}

int32_t PromotionClip(uint32_t classes, int32_t action, int32_t type, int32_t clip) noexcept
{
    constexpr int32_t kVeteranAction = 2;
    constexpr int32_t kPromotionClip = 69;
    constexpr int32_t kDanceClip     = 61;
    constexpr int32_t kFidgetClip    = 2;
    if (!(classes & ClassMaskOfType(type)) || action != kVeteranAction || clip != kPromotionClip)
    {
        return clip;
    }
    if (type == 19 || type == 20)
    {
        return kDanceClip;
    }
    return type == 25 || type == 26 ? kFidgetClip : clip;
}

} // namespace rerevved::naval_air_rank
