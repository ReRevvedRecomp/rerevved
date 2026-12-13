#include "unit_body_names.h"

#include <algorithm>
#include <cstring>

#include "crossbow_archer_unit.h"
#include "unit_catalog_api.h"

namespace rerevved::unit_body_names
{

namespace
{

constexpr std::string_view kExtension = ".xml";

std::shared_mutex registryMutex;
std::vector<Rule> registry;

bool isStemCharacter(char ch)
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') || ch == '_';
}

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

template <size_t N>
void clearTail(char (&text)[N])
{
    const size_t length = std::strlen(text);
    std::memset(text + length, 0, N - length);
}

} // namespace

bool IsBodyNameValid(std::string_view name)
{
    if (name.size() <= kExtension.size() || name.size() > kMaximumNameLength ||
        !name.ends_with(kExtension))
    {
        return false;
    }
    const auto stem = name.substr(0, name.size() - kExtension.size());
    return std::ranges::all_of(stem, isStemCharacter);
}

std::string SelectBodyName(CivilizationId civilization, UnitTypeId unitType)
{
    UnitIdentityId identity = UNIT_IDENTITY_BASE;
    if (!unit_catalog::TryResolveUnitIdentity(civilization, unitType, identity))
    {
        return {};
    }
    if (identity != UNIT_IDENTITY_BASE)
    {
        std::shared_lock lock(registryMutex);
        for (const auto& rule : registry)
        {
            if (rule.identity == identity)
            {
                return rule.body;
            }
        }
    }
    return unitType == UNIT_TYPE_CROSSBOW_ARCHER ? crossbow_archer_unit::PublishedBody() : std::string();
}

size_t RuleCount()
{
    std::shared_lock lock(registryMutex);
    return registry.size();
}

int32_t NormalizeRequest(const Rule* rule, Rule& normalized) noexcept
{
    if (!rule || rule->structSize < sizeof(Rule) || !validId(rule->providerId) ||
        !validId(rule->ruleId) || rule->identity <= UNIT_IDENTITY_BASE ||
        rule->identity >= UNIT_IDENTITY_COUNT ||
        !std::memchr(rule->body, '\0', sizeof(rule->body)) || !IsBodyNameValid(rule->body))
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
    clearTail(normalized.providerId);
    clearTail(normalized.ruleId);
    clearTail(normalized.body);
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
        failingOffset    = i;
        const auto& rule = requests[i];
        // One rule ID names one body, and one identity takes one body.
        const auto holder = std::find_if(candidate.begin(), candidate.end(), [&](const auto& existing)
                                         {
                                             return sameKey(existing, rule) || existing.identity == rule.identity;
                                         });
        if (holder != candidate.end())
        {
            if ((exclusive && static_cast<size_t>(holder - candidate.begin()) < retainedCount) || std::memcmp(&*holder, &rule, sizeof(Rule)) != 0)
            {
                return kConflict;
            }
            continue;
        }
        if (checkpoint)
        {
            checkpoint();
        }
        candidate.push_back(rule);
    }
    return 0;
}

void CommitCandidate(std::vector<Rule>& candidate) noexcept
{
    registry.swap(candidate);
}

void ResetForTests()
{
    std::unique_lock lock(registryMutex);
    registry.clear();
}

} // namespace rerevved::unit_body_names
