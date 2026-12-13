#include "crossbow_archer_unit.h"
#include "unit_body_names.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace rerevved::crossbow_archer_unit
{
namespace
{

std::shared_mutex                registryMutex;
std::vector<Rule>                registry;
std::atomic<PublicationListener> publicationListener{ nullptr };

std::array<std::atomic<int32_t>, kCountRows> counts{};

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

template <size_t N>
void clearTail(char (&text)[N])
{
    const size_t length = std::strlen(text);
    std::memset(text + length, 0, N - length);
}

void putU16(Record& record, uint32_t offset, uint16_t value)
{
    record[offset]     = static_cast<uint8_t>(value >> 8);
    record[offset + 1] = static_cast<uint8_t>(value);
}

bool isStatsValid(const Stats& stats) noexcept
{
    return stats.attack >= 0 && stats.attack <= kMaximumStrength && stats.defense >= 0 && stats.defense <= kMaximumStrength &&
           stats.production >= kMinimumProduction && stats.production <= kMaximumProduction && stats.production % kProductionStep == 0;
}

} // namespace

std::optional<Stats> PublishedStats()
{
    std::shared_lock lock(registryMutex);
    if (registry.empty())
    {
        return std::nullopt;
    }
    return Stats{ registry.front().attack, registry.front().defense, registry.front().production };
}

std::string PublishedBody()
{
    std::shared_lock lock(registryMutex);
    return registry.empty() ? std::string() : std::string(registry.front().body);
}

size_t RuleCount()
{
    std::shared_lock lock(registryMutex);
    return registry.size();
}

int32_t NormalizeRequest(const Rule* rule, Rule& normalized) noexcept
{
    if (!rule || rule->structSize < sizeof(Rule) || !validId(rule->providerId) || !validId(rule->ruleId) ||
        !isStatsValid({ rule->attack, rule->defense, rule->production }) || !std::memchr(rule->body, '\0', sizeof(rule->body)) ||
        (rule->body[0] && !unit_body_names::IsBodyNameValid(rule->body)))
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
        failingOffset = i;
        if (!candidate.empty())
        {
            if ((exclusive && retainedCount > 0) || std::memcmp(&candidate.front(), &requests[i], sizeof(Rule)) != 0)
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
    return 0;
}

void SetPublicationListener(PublicationListener listener) noexcept
{
    publicationListener.store(listener, std::memory_order_release);
}

void CommitCandidate(std::vector<Rule>& candidate) noexcept
{
    registry.swap(candidate);
    if (const auto listener = publicationListener.load(std::memory_order_acquire))
    {
        listener(registry.empty() ? std::nullopt : std::optional<Stats>(Stats{ registry.front().attack, registry.front().defense, registry.front().production }));
    }
}

void ResetForTests()
{
    std::unique_lock lock(registryMutex);
    registry.clear();
    ClearCounts();
}

Record BuildRecord(const Record& archer, const std::optional<Stats>& stats)
{
    Record record = archer;
    if (stats)
    {
        record[kAttackOffset]  = static_cast<uint8_t>(stats->attack);
        record[kDefenseOffset] = static_cast<uint8_t>(stats->defense);
        record[kCostOffset]    = static_cast<uint8_t>(stats->production / kProductionStep);
    }
    // Technology 0 is "never", so the unit stays unbuildable until a rule is published.
    putU16(record, kTechnologyOffset, stats ? kEngineering : kNever);
    putU16(record, kHiddenByOffset, kMassProduction);
    putU16(record, kHiddenBy2Offset, kNever);
    return record;
}

bool InstallRecord(Memory& memory, const std::optional<Stats>& stats)
{
    Record archer{};
    if (!memory.Read(kArcherAddress, archer.data(), static_cast<uint32_t>(archer.size())))
    {
        return false;
    }
    const Record record = BuildRecord(archer, stats);
    if (!memory.Write(kRecordAddress, record.data(), static_cast<uint32_t>(record.size())))
    {
        return false;
    }
    // Engineering hides the Archer and lets Leonardo's Workshop upgrade it, which pairs the
    // hidden-by technology of one record with the required technology of another.
    Record hidden{};
    putU16(hidden, 0, stats ? kEngineering : kArcherRetailHiddenBy);
    return memory.Write(kArcherAddress + kHiddenByOffset, hidden.data(), 2);
}

void ClearCounts() noexcept
{
    for (auto& count : counts)
    {
        count.store(0, std::memory_order_relaxed);
    }
}

void CountUnit(int32_t player) noexcept
{
    if (player >= 0 && player < static_cast<int32_t>(kPlayerRows))
    {
        counts[static_cast<size_t>(player)].fetch_add(1, std::memory_order_relaxed);
    }
    // The native totals row counts every record the rebuild visits.
    counts[kTotalsRow].fetch_add(1, std::memory_order_relaxed);
}

int32_t RowCount(int32_t row) noexcept
{
    return row >= 0 && row < static_cast<int32_t>(kCountRows) ? counts[static_cast<size_t>(row)].load(std::memory_order_relaxed) : 0;
}

int32_t ServeCount(int32_t nativeCount, uint32_t byteOffset) noexcept
{
    // Offset 4 * (38 * row + 38) is the start of row + 1; a row of -1 is offset 0.
    if (byteOffset % kNativeRowBytes != 0)
    {
        return nativeCount;
    }
    return RowCount(static_cast<int32_t>(byteOffset / kNativeRowBytes) - 1);
}

int32_t NameIdentity(int32_t civilization) noexcept
{
    return civilization == CIVILIZATION_CHINESE ? kChuKoNuNameIdentity : kCrossbowArcherNameIdentity;
}

std::string ArmyName(std::string_view unitName, std::string_view crossbowArmyName)
{
    std::string name(kChuKoNuName);
    if (!unitName.empty() && crossbowArmyName.starts_with(unitName))
    {
        name.append(crossbowArmyName.substr(unitName.size()));
    }
    return name;
}

} // namespace rerevved::crossbow_archer_unit
