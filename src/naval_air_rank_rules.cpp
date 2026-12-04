#include "naval_air_rank_rules.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace rerevved::naval_air_rank
{
namespace
{

std::shared_mutex registryMutex;
std::vector<Rule> registry;
std::atomic<bool> published{ false };

constexpr uint32_t kUnitTable      = 0x830F2BF0;
constexpr uint32_t kUnitStride     = 0x54;
constexpr uint32_t kUnitsPerPlayer = 256;
constexpr uint32_t kPlayerCount    = 8;
constexpr uint32_t kBlockingFlags  = 0x6;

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
    return published.load(std::memory_order_acquire);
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
    published.store(!registry.empty(), std::memory_order_release);
}

void ResetForTests()
{
    std::unique_lock lock(registryMutex);
    registry.clear();
    published.store(false, std::memory_order_release);
}

bool RankEligibleType(int32_t type) noexcept
{
    return (type >= 19 && type <= 23) || type == 25 || type == 26;
}

uint32_t RankGateFlags(bool enabled, int32_t type, uint32_t nativeFlags) noexcept
{
    return enabled && RankEligibleType(type) ? 0 : nativeFlags & kBlockingFlags;
}

bool SkipsVeteranAction(World& world, uint32_t unitOffset)
{
    constexpr uint32_t playerStride = kUnitStride * kUnitsPerPlayer;
    if (unitOffset % kUnitStride != 0 || unitOffset >= playerStride * kPlayerCount)
    {
        return false;
    }
    uint8_t record[2]{};
    if (!world.Read(kUnitTable + unitOffset, record, sizeof(record)))
    {
        return false;
    }
    // Byte 0 is the record owner and byte 1 its type; a record owned by another player is not this slot's unit.
    return record[0] == unitOffset / playerStride && RankEligibleType(static_cast<int8_t>(record[1]));
}

} // namespace rerevved::naval_air_rank
