#include "naval_air_upgrade_rules.h"

#include "naval_air_rank_rules.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <memory>

namespace rerevved::naval_air_upgrade
{
namespace
{

std::shared_mutex registryMutex;
std::vector<Rule> registry;
std::atomic<bool> published{ false };

// Snapshots are never freed while the process runs: a hook may still hold the
// previous pointer when a commit publishes the next one.
std::atomic<const Snapshot*>           current{ nullptr };
std::atomic<const Snapshot*>           currentShips{ nullptr };
std::atomic<const Snapshot*>           currentPlanes{ nullptr };
std::vector<std::unique_ptr<Snapshot>> retired;
std::unique_ptr<Snapshot>              pending[3];

constexpr uint32_t kUnitTable      = 0x830F2BF0;
constexpr uint32_t kUnitStride     = 0x54;
constexpr uint32_t kUnitsPerPlayer = 256;
constexpr uint32_t kPlayerCount    = 8;
constexpr uint32_t kUnitReadSize   = 0x20;
constexpr uint32_t kWordOffset     = 0x10;
constexpr uint32_t kRankOffset     = 5;
constexpr uint8_t  kEliteRank      = 3;
constexpr uint32_t kStateOffset    = 0x0C;
constexpr uint32_t kKilledFlag     = 0x80000000;
constexpr uint32_t kSlotOffset     = 0x30;
constexpr uint32_t kObjectOffset   = 0x3C;
constexpr uint32_t kBackPointer    = 0x84;
constexpr uint32_t kMovementOffset = 2;
constexpr uint32_t kXOffset        = 0x1C;
constexpr uint32_t kYOffset        = 0x1E;

constexpr uint32_t kDefinitionTable  = 0x82F700D8;
constexpr uint32_t kDefinitionStride = 148;
constexpr uint32_t kDefinitionFlags  = 0x50;
constexpr int32_t  kLastUnitType     = 38;
constexpr uint32_t kTileFlagPlane    = 0x8312A608;
constexpr uint32_t kTerrainPlane     = 0x8312B288;
constexpr uint8_t  kSeaTerrain       = 0;
constexpr uint32_t kTileStride       = 40;
constexpr uint32_t kMapWidth         = 0x82F77364;
constexpr uint32_t kMapHeight        = 0x82F77448;
constexpr int32_t  kMaxMovement      = 127;
// Native percent upgrades add whole percentage points; a support numerator scales by percent of 100.
constexpr int64_t kPercentBase = 100;
constexpr int32_t kLastIndex   = kFirstIndex + static_cast<int32_t>(kSlotCount) - 1;

// Addresses of the nine lowercase UPGRADE_ key strings the native icon switch appends.
constexpr uint32_t kIconKeys[kIconCount] = {
    0x82125DB4, 0x82125DBC, 0x82125DCC, 0x82125DD8, 0x82125DE0, 0x82125DEC, 0x82125DF8, 0x82125E00, 0x82125E08
};

thread_local int32_t shownClass = -1;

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

bool sameSlot(const Rule& left, const Rule& right)
{
    return left.unitClass == right.unitClass && left.slot == right.slot;
}

template <size_t N>
bool validText(const char (&text)[N], size_t maxLength)
{
    const void* end = std::memchr(text, '\0', N);
    if (!end)
    {
        return false;
    }
    const size_t length = static_cast<size_t>(static_cast<const char*>(end) - text);
    return length >= 1 && length <= maxLength && std::all_of(text, text + length, [](unsigned char c)
                                                             {
                                                                 return c >= 32 && c <= 126;
                                                             });
}

template <size_t N>
void clearTail(char (&text)[N])
{
    const size_t length = std::strlen(text);
    std::memset(text + length + 1, 0, N - length - 1);
}

bool validIcon(const Rule& rule)
{
    const void* end = std::memchr(rule.iconKey, '\0', sizeof(rule.iconKey));
    if (!end)
    {
        return false;
    }
    const std::string_view key(rule.iconKey, static_cast<size_t>(static_cast<const char*>(end) - rule.iconKey));
    if (rule.icon >= 0 && rule.icon < static_cast<int32_t>(kIconCount))
    {
        return key.empty();
    }
    return rule.icon == kIconPackage && IsValidIconKey(key);
}

uint32_t u32(const uint8_t* bytes)
{
    return (uint32_t{ bytes[0] } << 24) | (uint32_t{ bytes[1] } << 16) | (uint32_t{ bytes[2] } << 8) | bytes[3];
}

bool readWord(World& world, uint32_t address, uint32_t& value)
{
    uint8_t bytes[4]{};
    if (!world.Read(address, bytes, sizeof(bytes)))
    {
        return false;
    }
    value = u32(bytes);
    return true;
}

// FNV-1a over each word as four big-endian bytes.
uint32_t hashWords(std::span<const uint32_t> words) noexcept
{
    constexpr uint32_t kOffsetBasis = 0x811C9DC5;
    constexpr uint32_t kPrime       = 0x01000193;
    uint32_t           hash         = kOffsetBasis;
    for (const uint32_t word : words)
    {
        for (int shift = 24; shift >= 0; shift -= 8)
        {
            hash = (hash ^ ((word >> shift) & 0xFF)) * kPrime;
        }
    }
    return hash;
}

int32_t clampToInt32(int64_t value) noexcept
{
    return static_cast<int32_t>(std::clamp<int64_t>(value, INT32_MIN, INT32_MAX));
}

// `onlyIndex` below the first index visits every held bit.
template <typename Accept>
int64_t sumHeld(const Snapshot* snapshot, const UnitView& unit, int32_t effect, int32_t onlyIndex, Accept accept)
{
    int64_t total = 0;
    for (int32_t index = kFirstIndex; index <= kLastIndex; ++index)
    {
        if ((onlyIndex >= kFirstIndex && index != onlyIndex) || !(unit.word & (1u << index)))
        {
            continue;
        }
        const Rule* rule = snapshot->Find(unit.unitClass, index - kFirstIndex);
        if (rule && rule->effect == effect && accept(*rule))
        {
            total += rule->amount;
        }
    }
    return total;
}

bool anyHeld(const Snapshot* snapshot, const UnitView& unit, int32_t effect)
{
    for (int32_t index = kFirstIndex; index <= kLastIndex; ++index)
    {
        const Rule* rule = (unit.word & (1u << index)) ? snapshot->Find(unit.unitClass, index - kFirstIndex) : nullptr;
        if (rule && rule->effect == effect)
        {
            return true;
        }
    }
    return false;
}

std::unique_ptr<Snapshot> makeSnapshot(const std::vector<Rule>& rules, uint32_t classes)
{
    auto snapshot = std::make_unique<Snapshot>();
    std::memset(snapshot.get(), 0, sizeof(Snapshot));
    for (const auto& rule : rules)
    {
        if (!(classes & (1u << rule.unitClass)))
        {
            continue;
        }
        snapshot->rules[rule.unitClass][rule.slot] = rule;
        snapshot->slotMask[rule.unitClass] |= 1u << rule.slot;
    }
    return snapshot;
}

} // namespace

const Rule* Snapshot::Find(int32_t unitClass, int32_t slot) const noexcept
{
    if (unitClass < 0 || unitClass >= static_cast<int32_t>(kClassCount) || slot < 0 || slot >= static_cast<int32_t>(kSlotCount) ||
        !(slotMask[unitClass] & (1u << slot)))
    {
        return nullptr;
    }
    return &rules[unitClass][slot];
}

uint32_t Snapshot::SlotMask(int32_t unitClass) const noexcept
{
    return unitClass >= 0 && unitClass < static_cast<int32_t>(kClassCount) ? slotMask[unitClass] : 0;
}

bool IsEnabled() noexcept
{
    return published.load(std::memory_order_acquire);
}

size_t RuleCount()
{
    std::shared_lock lock(registryMutex);
    return registry.size();
}

bool IsValidIconKey(std::string_view key) noexcept
{
    return !key.empty() && key.size() <= kMaxIconKeyLength && std::all_of(key.begin(), key.end(), [](char c)
                                                                          {
                                                                              return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
                                                                          });
}

const char* InvalidReason(const Rule& rule) noexcept
{
    if (rule.unitClass < 0 || rule.unitClass >= static_cast<int32_t>(kClassCount))
    {
        return "class: invalid";
    }
    if (rule.slot < 0 || rule.slot >= static_cast<int32_t>(kSlotCount))
    {
        return "slot: expected 0..5";
    }
    if (!validIcon(rule))
    {
        return "icon: invalid";
    }
    if (rule.against < kAgainstNone || rule.against > kAgainstAny)
    {
        return "against: invalid";
    }
    if (rule.amount < -kMaxAmount || rule.amount > kMaxAmount)
    {
        return "amount: expected -1000..1000";
    }
    switch (rule.effect)
    {
        case kEffectAttackPercent:
            if (rule.against == kAgainstNone)
            {
                return "against: required for a percent effect";
            }
            break;
        case kEffectDefensePercent:
            if (rule.against == kAgainstNone)
            {
                return "against: required for a percent effect";
            }
            if (rule.against == kAgainstCity)
            {
                return "against: defense_percent cannot target a city";
            }
            break;
        case kEffectMovement:
        case kEffectNavalSupportPercent:
            if (rule.against != kAgainstNone)
            {
                return "against: not allowed for this effect";
            }
            break;
        case kEffectCapturePercent:
            if (rule.unitClass != kClassShip)
            {
                return "class: capture_percent requires ship";
            }
            if (rule.against != kAgainstNone)
            {
                return "against: not allowed for this effect";
            }
            if (rule.amount < 1 || rule.amount > kMaxCapturePercent)
            {
                return "amount: expected 1..100 for capture_percent";
            }
            break;
        default:
            return "effect: invalid";
    }
    if (!validText(rule.name, kMaxNameLength))
    {
        return kNameReason;
    }
    if (!validText(rule.moniker, kMaxMonikerLength))
    {
        return kMonikerReason;
    }
    if (!validText(rule.description, kMaxDescriptionLength))
    {
        return kDescriptionReason;
    }
    return nullptr;
}

int32_t NormalizeRequest(const Rule* rule, Rule& normalized) noexcept
{
    if (!rule || rule->structSize < sizeof(Rule) || !validId(rule->providerId) || !validId(rule->ruleId))
    {
        return kInvalidArgument;
    }
    if (InvalidReason(*rule))
    {
        return kInvalidArgument;
    }
    normalized            = *rule;
    normalized.structSize = sizeof(Rule);
    clearTail(normalized.providerId);
    clearTail(normalized.ruleId);
    clearTail(normalized.name);
    clearTail(normalized.moniker);
    clearTail(normalized.description);
    clearTail(normalized.iconKey);
    return 0;
}

std::unique_lock<std::shared_mutex> AcquirePublicationLock()
{
    return std::unique_lock(registryMutex);
}

int32_t BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)(), std::span<const Rule> removed, bool exclusive)
{
    failingOffset = 0;
    for (auto& snapshot : pending)
    {
        snapshot.reset();
    }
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
        if (std::any_of(candidate.begin(), candidate.end(), [&](const auto& existing)
                        {
                            return sameSlot(existing, requests[i]);
                        }))
        {
            return kConflict;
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
    if (!candidate.empty())
    {
        if (checkpoint)
        {
            checkpoint();
        }
        retired.reserve(retired.size() + 3);
        auto all    = makeSnapshot(candidate, naval_air_rank::kClassAll);
        auto ships  = makeSnapshot(candidate, naval_air_rank::kClassShip);
        auto planes = makeSnapshot(candidate, naval_air_rank::kClassPlane);
        pending[0]  = std::move(all);
        pending[1]  = std::move(ships);
        pending[2]  = std::move(planes);
    }
    return 0;
}

void CommitCandidate(std::vector<Rule>& candidate) noexcept
{
    registry.swap(candidate);
    published.store(!registry.empty(), std::memory_order_release);
    const Snapshot* next[3]{};
    for (size_t i = 0; i < 3; ++i)
    {
        next[i] = pending[i].get();
        if (pending[i])
        {
            // BuildCandidate reserved the room, so this cannot allocate.
            retired.push_back(std::move(pending[i]));
        }
    }
    current.store(registry.empty() ? nullptr : next[0], std::memory_order_release);
    currentShips.store(registry.empty() ? nullptr : next[1], std::memory_order_release);
    currentPlanes.store(registry.empty() ? nullptr : next[2], std::memory_order_release);
}

void ResetForTests()
{
    std::unique_lock lock(registryMutex);
    registry.clear();
    published.store(false, std::memory_order_release);
    current.store(nullptr, std::memory_order_release);
    currentShips.store(nullptr, std::memory_order_release);
    currentPlanes.store(nullptr, std::memory_order_release);
    for (auto& snapshot : pending)
    {
        snapshot.reset();
    }
    retired.clear();
    shownClass = -1;
}

const Snapshot* Current() noexcept
{
    return current.load(std::memory_order_acquire);
}

const Snapshot* Active() noexcept
{
    const uint32_t  classes  = naval_air_rank::EnabledClasses();
    const Snapshot* snapshot = classes == naval_air_rank::kClassAll ? Current() : classes == naval_air_rank::kClassShip ? currentShips.load(std::memory_order_acquire)
                                                                              : classes == naval_air_rank::kClassPlane  ? currentPlanes.load(std::memory_order_acquire)
                                                                                                                        : nullptr;
    return snapshot && (snapshot->SlotMask(kClassShip) | snapshot->SlotMask(kClassPlane)) ? snapshot : nullptr;
}

int32_t ClassOfType(int32_t type) noexcept
{
    if (type >= 19 && type <= 23)
    {
        return kClassShip;
    }
    return type == 25 || type == 26 ? kClassPlane : -1;
}

uint32_t UpgradeGateFlags(const Snapshot* snapshot, int32_t type, uint32_t nativeFlags) noexcept
{
    return snapshot && snapshot->SlotMask(ClassOfType(type)) ? 0 : nativeFlags;
}

bool ReadUnit(World& world, uint32_t unitOffset, UnitView& unit)
{
    constexpr uint32_t playerStride = kUnitStride * kUnitsPerPlayer;
    if (unitOffset % kUnitStride != 0 || unitOffset >= playerStride * kPlayerCount)
    {
        return false;
    }
    uint8_t record[kUnitReadSize]{};
    if (!world.Read(kUnitTable + unitOffset, record, sizeof(record)))
    {
        return false;
    }
    // Byte 0 is the record owner and byte 1 its type; a record owned by another player is not this slot's unit.
    if (record[0] != unitOffset / playerStride)
    {
        return false;
    }
    unit.type      = static_cast<int8_t>(record[1]);
    unit.unitClass = ClassOfType(unit.type);
    unit.word      = u32(record + kWordOffset);
    unit.x         = static_cast<int16_t>((record[kXOffset] << 8) | record[kXOffset + 1]);
    unit.y         = static_cast<int16_t>((record[kYOffset] << 8) | record[kYOffset + 1]);
    unit.killed    = (u32(record + kStateOffset) & kKilledFlag) != 0;
    return true;
}

uint32_t UnitGateFlags(World& world, const Snapshot* snapshot, uint32_t unitOffset, uint32_t nativeFlags)
{
    UnitView unit{};
    if (!snapshot || !ReadUnit(world, unitOffset, unit) || !snapshot->SlotMask(unit.unitClass))
    {
        return nativeFlags;
    }
    return 0;
}

bool UpgradesExhausted(World& world, const Snapshot* snapshot, uint32_t unitOffset)
{
    UnitView unit{};
    if (!snapshot || !ReadUnit(world, unitOffset, unit))
    {
        return false;
    }
    const uint32_t mask = snapshot->SlotMask(unit.unitClass);
    return mask && ((unit.word >> kFirstIndex) & mask) == mask;
}

bool UnitOffset(int32_t player, int32_t slot, uint32_t& offset) noexcept
{
    if (player < 0 || player >= static_cast<int32_t>(kPlayerCount) || slot < 0 || slot >= static_cast<int32_t>(kUnitsPerPlayer))
    {
        return false;
    }
    offset = kUnitStride * (kUnitsPerPlayer * static_cast<uint32_t>(player) + static_cast<uint32_t>(slot));
    return true;
}

bool UnitIndex(uint32_t offset, int32_t& player, int32_t& slot) noexcept
{
    constexpr uint32_t playerStride = kUnitStride * kUnitsPerPlayer;
    if (offset % kUnitStride != 0 || offset >= playerStride * kPlayerCount)
    {
        return false;
    }
    player = static_cast<int32_t>(offset / playerStride);
    slot   = static_cast<int32_t>((offset % playerStride) / kUnitStride);
    return true;
}

int32_t UnitClassOf(World& world, const Snapshot* snapshot, int32_t player, int32_t slot)
{
    uint32_t offset = 0;
    UnitView unit{};
    if (!snapshot || !UnitOffset(player, slot, offset) || !ReadUnit(world, offset, unit) || !snapshot->SlotMask(unit.unitClass))
    {
        return -1;
    }
    return unit.unitClass;
}

bool PickCandidate(World& world, const Snapshot* snapshot, int32_t player, int32_t slot, int32_t tries, int32_t& index)
{
    const int32_t unitClass = UnitClassOf(world, snapshot, player, slot);
    if (unitClass < 0 || tries < 0)
    {
        return false;
    }
    const uint32_t mask  = snapshot->SlotMask(unitClass);
    const uint32_t count = static_cast<uint32_t>(std::popcount(mask));
    uint32_t       skip  = (static_cast<uint32_t>(player) + static_cast<uint32_t>(slot) + static_cast<uint32_t>(tries)) % count;
    for (uint32_t bit = 0; bit < kSlotCount; ++bit)
    {
        if (mask & (1u << bit))
        {
            if (skip == 0)
            {
                index = kFirstIndex + static_cast<int32_t>(bit);
                return true;
            }
            --skip;
        }
    }
    return false;
}

int32_t NextHeldIndex(World& world, const Snapshot* snapshot, uint32_t unitOffset, int32_t from)
{
    UnitView unit{};
    if (!snapshot || !ReadUnit(world, unitOffset, unit))
    {
        return -1;
    }
    const uint32_t mask = snapshot->SlotMask(unit.unitClass);
    for (int32_t index = std::max(from, kFirstIndex); index <= kLastIndex; ++index)
    {
        if ((mask & (1u << (index - kFirstIndex))) && (unit.word & (1u << index)))
        {
            return index;
        }
    }
    return -1;
}

bool NothingLeftToOffer(World& world, const Snapshot* snapshot, int32_t player, int32_t slot, uint32_t heldMask)
{
    const int32_t unitClass = UnitClassOf(world, snapshot, player, slot);
    if (unitClass < 0)
    {
        return false;
    }
    const uint32_t mask = snapshot->SlotMask(unitClass);
    return mask && ((heldMask >> kFirstIndex) & mask) == mask;
}

const Rule* HeldRule(World& world, const Snapshot* snapshot, uint32_t unitOffset, int32_t index)
{
    UnitView unit{};
    if (!snapshot || index < kFirstIndex || index > kLastIndex || !ReadUnit(world, unitOffset, unit) || !(unit.word & (1u << index)))
    {
        return nullptr;
    }
    return snapshot->Find(unit.unitClass, index - kFirstIndex);
}

bool PlaceCardIcon(uint32_t position, CardIconPlacement& placement) noexcept
{
    // The card script centers a 32-unit symbol at 75 percent on these cell coordinates,
    // three to a row in three rows, filling rows from the bottom.
    constexpr double   kCells[]  = { 2.0, 24.0, 48.0 };
    constexpr double   kCellSize = 24.0;
    constexpr double   kIconSize = 128.0;
    constexpr uint32_t kColumns  = 3;
    if (position >= 3 * kColumns)
    {
        return false;
    }
    placement.x     = kCells[position % kColumns] - kCellSize / 2;
    placement.y     = kCells[2 - position / kColumns] - kCellSize / 2;
    placement.scale = 100.0 * kCellSize / kIconSize;
    return true;
}

bool AgainstMatches(int32_t against, uint32_t definitionFlags, uint16_t tileFlags) noexcept
{
    const bool ship = (definitionFlags & kShipFlag) != 0;
    const bool air  = (definitionFlags & kAirFlag) != 0;
    switch (against)
    {
        case kAgainstCity:
            return (tileFlags & kTileCity) != 0;
        case kAgainstShip:
            return ship;
        case kAgainstAir:
            return air;
        case kAgainstLand:
            return !ship && !air;
        case kAgainstAny:
            return true;
        default:
            return false;
    }
}

static bool readDefinitionFlags(World& world, int32_t type, uint32_t& flags)
{
    return type >= 0 && type <= kLastUnitType && readWord(world, kDefinitionTable + kDefinitionStride * static_cast<uint32_t>(type) + kDefinitionFlags, flags);
}

// Unknown flags match `any` only.
static int32_t matchingPercent(const Snapshot* snapshot, const UnitView& holder, int32_t effect, bool flagsKnown, uint32_t flags, uint16_t tileFlags, std::string* lines = nullptr)
{
    return clampToInt32(sumHeld(snapshot, holder, effect, -1, [&](const Rule& rule)
                                {
                                    const bool matches = flagsKnown ? AgainstMatches(rule.against, flags, tileFlags) : rule.against == kAgainstAny;
                                    if (matches && lines && rule.amount != 0)
                                    {
                                        const size_t length = strnlen(rule.name, sizeof(rule.name));
                                        lines->append(rule.name, length).append(rule.amount < 0 ? " " : " +").append(std::to_string(rule.amount)).append("%\n");
                                    }
                                    return matches;
                                }));
}

int32_t CombatPercent(World& world, const Snapshot* snapshot, int32_t effect, int32_t holderPlayer, int32_t holderSlot, int32_t opponentPlayer, int32_t opponentSlot, std::string* lines)
{
    uint32_t   holderOffset   = 0;
    uint32_t   opponentOffset = 0;
    UnitView   holder{};
    UnitView   opponent{};
    const bool attacking = effect == kEffectAttackPercent;
    if (!snapshot || (!attacking && effect != kEffectDefensePercent) || !UnitOffset(holderPlayer, holderSlot, holderOffset) ||
        !UnitOffset(opponentPlayer, opponentSlot, opponentOffset) || !ReadUnit(world, holderOffset, holder) || !anyHeld(snapshot, holder, effect))
    {
        return 0;
    }
    uint32_t flags = 0;
    if (!ReadUnit(world, opponentOffset, opponent) || !readDefinitionFlags(world, opponent.type, flags))
    {
        return 0;
    }
    // A defender's tile only matters to a city rule; an unreadable tile is no city.
    uint16_t tileFlags = 0;
    uint32_t width     = 0;
    uint32_t height    = 0;
    uint8_t  tile[2]{};
    if (attacking && readWord(world, kMapWidth, width) && readWord(world, kMapHeight, height) && opponent.x >= 0 && opponent.y >= 0 &&
        static_cast<uint32_t>(opponent.x) < width && static_cast<uint32_t>(opponent.y) < height &&
        world.Read(kTileFlagPlane + 2 * (kTileStride * static_cast<uint32_t>(opponent.x) + static_cast<uint32_t>(opponent.y)), tile, sizeof(tile)))
    {
        tileFlags = static_cast<uint16_t>((tile[0] << 8) | tile[1]);
    }
    return matchingPercent(snapshot, holder, effect, true, flags, tileFlags, lines);
}

int32_t DefensePercentAgainstType(World& world, const Snapshot* snapshot, int32_t holderPlayer, int32_t holderSlot, int32_t attackerType)
{
    uint32_t holderOffset = 0;
    UnitView holder{};
    if (!snapshot || !UnitOffset(holderPlayer, holderSlot, holderOffset) || !ReadUnit(world, holderOffset, holder) || !anyHeld(snapshot, holder, kEffectDefensePercent))
    {
        return 0;
    }
    uint32_t   flags = 0;
    const bool known = readDefinitionFlags(world, attackerType, flags);
    return matchingPercent(snapshot, holder, kEffectDefensePercent, known, flags, 0);
}

int32_t AddCombatPercent(int32_t nativeValue, int32_t percent) noexcept
{
    const int64_t sum = int64_t{ nativeValue } + percent;
    return sum < INT32_MIN || sum > INT32_MAX ? nativeValue : static_cast<int32_t>(sum);
}

int32_t AddDefenderChoicePercent(int32_t nativeValue, int32_t percent) noexcept
{
    constexpr int32_t kLowestChoicePercent = -99;
    const int32_t     sum                  = AddCombatPercent(nativeValue, percent);
    return sum >= nativeValue ? sum : std::max(sum, std::min(nativeValue, kLowestChoicePercent));
}

int32_t MovementBonus(World& world, const Snapshot* snapshot, uint32_t unitOffset, int32_t index)
{
    UnitView unit{};
    if (!snapshot || !ReadUnit(world, unitOffset, unit) || !snapshot->SlotMask(unit.unitClass))
    {
        return 0;
    }
    return clampToInt32(sumHeld(snapshot, unit, kEffectMovement, index, [](const Rule&)
                                {
                                    return true;
                                }));
}

uint8_t AddMovement(uint8_t current, int32_t bonus) noexcept
{
    if (current > kMaxMovement)
    {
        return current;
    }
    return static_cast<uint8_t>(std::clamp<int64_t>(int64_t{ current } + bonus, 0, kMaxMovement));
}

bool ApplyMovementBonus(World& world, const Snapshot* snapshot, uint32_t unitOffset, int32_t index)
{
    const int32_t bonus   = MovementBonus(world, snapshot, unitOffset, index);
    uint8_t       current = 0;
    if (bonus == 0 || !world.Read(kUnitTable + unitOffset + kMovementOffset, &current, 1))
    {
        return false;
    }
    const uint8_t next = AddMovement(current, bonus);
    return next != current && world.Write(kUnitTable + unitOffset + kMovementOffset, &next, 1);
}

int32_t SupportNumerator(World& world, const Snapshot* snapshot, int32_t player, int32_t slot, int32_t numerator)
{
    uint32_t offset = 0;
    UnitView unit{};
    if (!snapshot || !UnitOffset(player, slot, offset) || !ReadUnit(world, offset, unit) || !snapshot->SlotMask(unit.unitClass))
    {
        return numerator;
    }
    const int64_t percent = sumHeld(snapshot, unit, kEffectNavalSupportPercent, -1, [](const Rule&)
                                    {
                                        return true;
                                    });
    if (percent == 0)
    {
        return numerator;
    }
    return clampToInt32(int64_t{ numerator } * std::max<int64_t>(0, kPercentBase + percent) / kPercentBase);
}

uint32_t CaptureRoll(uint32_t turn, const CaptureClaim& claim, int32_t x, int32_t y) noexcept
{
    const uint32_t inputs[] = { turn,
                                static_cast<uint32_t>(claim.attackerPlayer),
                                static_cast<uint32_t>(claim.attackerSlot),
                                static_cast<uint32_t>(claim.defenderPlayer),
                                static_cast<uint32_t>(claim.defenderSlot),
                                static_cast<uint32_t>(x),
                                static_cast<uint32_t>(y) };
    return hashWords(inputs) % 100;
}

int32_t AutomaticUpgradeSlot(uint32_t publishedMask, uint32_t unitWord, uint32_t turn, int32_t player, int32_t slot) noexcept
{
    constexpr uint32_t kAllSlots = (1u << kSlotCount) - 1;
    const uint32_t     unheld    = publishedMask & ~(unitWord >> kFirstIndex) & kAllSlots;
    if (!unheld)
    {
        return -1;
    }
    const uint32_t inputs[] = { turn, static_cast<uint32_t>(player), static_cast<uint32_t>(slot), unitWord };
    uint32_t       skip     = hashWords(inputs) % static_cast<uint32_t>(std::popcount(unheld));
    for (int32_t bit = 0; bit < static_cast<int32_t>(kSlotCount); ++bit)
    {
        if ((unheld & (1u << bit)) && skip-- == 0)
        {
            return bit;
        }
    }
    return -1;
}

int32_t GrantAutomaticUpgrade(World& world, const Snapshot* snapshot, uint32_t unitOffset, uint32_t humanMask, uint32_t turn)
{
    int32_t  player = 0;
    int32_t  slot   = 0;
    UnitView unit{};
    uint8_t  rank = 0;
    if (!snapshot || !UnitIndex(unitOffset, player, slot) || ((humanMask >> player) & 1) || !ReadUnit(world, unitOffset, unit) ||
        !world.Read(kUnitTable + unitOffset + kRankOffset, &rank, 1) || rank != kEliteRank)
    {
        return -1;
    }
    const int32_t picked = AutomaticUpgradeSlot(snapshot->SlotMask(unit.unitClass), unit.word, turn, player, slot);
    if (picked < 0)
    {
        return -1;
    }
    const int32_t  index    = kFirstIndex + picked;
    const uint32_t word     = unit.word | (1u << index);
    const uint8_t  bytes[4] = { static_cast<uint8_t>(word >> 24), static_cast<uint8_t>(word >> 16), static_cast<uint8_t>(word >> 8), static_cast<uint8_t>(word) };
    const uint8_t  demoted  = rank - 1;
    if (!world.Write(kUnitTable + unitOffset + kWordOffset, bytes, sizeof(bytes)) || !world.Write(kUnitTable + unitOffset + kRankOffset, &demoted, 1))
    {
        return -1;
    }
    ApplyMovementBonus(world, snapshot, unitOffset, index);
    return index;
}

int32_t CapturePercent(World& world, const Snapshot* snapshot, int32_t player, int32_t slot)
{
    uint32_t offset = 0;
    UnitView unit{};
    if (!snapshot || !UnitOffset(player, slot, offset) || !ReadUnit(world, offset, unit) || unit.unitClass != kClassShip)
    {
        return 0;
    }
    const int64_t percent = sumHeld(snapshot, unit, kEffectCapturePercent, -1, [](const Rule&)
                                    {
                                        return true;
                                    });
    return static_cast<int32_t>(std::min<int64_t>(percent, kMaxCapturePercent));
}

// Sea terrain with no city on the tile; any unreadable byte is no sea.
static bool openSea(World& world, int32_t x, int32_t y)
{
    uint32_t width  = 0;
    uint32_t height = 0;
    if (!readWord(world, kMapWidth, width) || !readWord(world, kMapHeight, height) || x < 0 || y < 0 || static_cast<uint32_t>(x) >= width || static_cast<uint32_t>(y) >= height)
    {
        return false;
    }
    const uint32_t index   = kTileStride * static_cast<uint32_t>(x) + static_cast<uint32_t>(y);
    uint8_t        terrain = 0xFF;
    uint8_t        tile[2]{};
    return world.Read(kTerrainPlane + index, &terrain, 1) && terrain == kSeaTerrain && world.Read(kTileFlagPlane + 2 * index, tile, sizeof(tile)) &&
           (((tile[0] << 8) | tile[1]) & kTileCity) == 0;
}

bool DecideCapture(World& world, const Snapshot* snapshot, int32_t attackerPlayer, int32_t attackerSlot, int32_t defenderPlayer, int32_t defenderSlot, CaptureClaim& claim)
{
    const int32_t percent        = CapturePercent(world, snapshot, attackerPlayer, attackerSlot);
    uint32_t      attackerOffset = 0;
    uint32_t      defenderOffset = 0;
    UnitView      attacker{};
    UnitView      defender{};
    uint32_t      flags = 0;
    uint32_t      turn  = 0;
    if (percent <= 0 || attackerPlayer == defenderPlayer || !UnitOffset(attackerPlayer, attackerSlot, attackerOffset) || !UnitOffset(defenderPlayer, defenderSlot, defenderOffset) ||
        !ReadUnit(world, attackerOffset, attacker) || !ReadUnit(world, defenderOffset, defender) || !readDefinitionFlags(world, defender.type, flags) || !(flags & kShipFlag) ||
        !openSea(world, defender.x, defender.y) || !readWord(world, kTurnWord, turn))
    {
        return false;
    }
    claim = { attackerPlayer, attackerSlot, attacker.type, defenderPlayer, defenderSlot, defender.type };
    return CaptureRoll(turn, claim, defender.x, defender.y) < static_cast<uint32_t>(percent);
}

bool ClaimStands(World& world, const CaptureClaim& claim, int32_t& x, int32_t& y)
{
    uint32_t attackerOffset = 0;
    uint32_t defenderOffset = 0;
    UnitView attacker{};
    UnitView defender{};
    if (!UnitOffset(claim.attackerPlayer, claim.attackerSlot, attackerOffset) || !UnitOffset(claim.defenderPlayer, claim.defenderSlot, defenderOffset) ||
        !ReadUnit(world, attackerOffset, attacker) || !ReadUnit(world, defenderOffset, defender) || attacker.killed || attacker.type != claim.attackerType ||
        attacker.unitClass != kClassShip || !defender.killed)
    {
        return false;
    }
    x = attacker.x;
    y = attacker.y;
    return true;
}

bool CreatedUnitMatches(World& world, int32_t owner, int32_t type, int32_t slot, int32_t x, int32_t y)
{
    uint32_t offset = 0;
    if (!UnitOffset(owner, slot, offset))
    {
        return false;
    }
    const uint32_t record = kUnitTable + offset;
    uint8_t        bytes[kObjectOffset + 4]{};
    if (!world.Read(record, bytes, sizeof(bytes)))
    {
        return false;
    }
    const auto s16 = [&](uint32_t at)
    {
        return static_cast<int16_t>((bytes[at] << 8) | bytes[at + 1]);
    };
    const uint32_t object      = u32(bytes + kObjectOffset);
    uint32_t       backPointer = 0;
    return bytes[0] == owner && bytes[1] == type && static_cast<uint16_t>(s16(kSlotOffset)) == slot && s16(kXOffset) == x && s16(kYOffset) == y && object >= 0x10000 &&
           object <= UINT32_MAX - kBackPointer - 4 && readWord(world, object + kBackPointer, backPointer) && backPointer == record;
}

TextToken ParseTextToken(const char* text, size_t length) noexcept
{
    if (length && text[0] == '@')
    {
        ++text;
        --length;
    }
    const auto is = [&](const char* name)
    {
        const size_t size = std::strlen(name);
        return size == length && std::equal(text, text + length, name, [](char a, char b)
                                            {
                                                return (a >= 'a' && a <= 'z' ? a - 32 : a) == b;
                                            });
    };
    if (is("POWERUP"))
    {
        return TextToken::kName;
    }
    if (is("POWERUPMONIKER"))
    {
        return TextToken::kMoniker;
    }
    return is("POWERUPEFFECT") ? TextToken::kEffect : TextToken::kNone;
}

const char* UpgradeText(const Rule& rule, TextToken token) noexcept
{
    switch (token)
    {
        case TextToken::kName:
            return rule.name;
        case TextToken::kMoniker:
            return rule.moniker;
        case TextToken::kEffect:
            return rule.description;
        case TextToken::kNone:
            break;
    }
    return nullptr;
}

uint32_t IconKeyAddress(int32_t icon) noexcept
{
    return icon >= 0 && icon < static_cast<int32_t>(kIconCount) ? kIconKeys[icon] : 0;
}

void NoteShownClass(int32_t unitClass) noexcept
{
    shownClass = unitClass;
}

int32_t ShownClass() noexcept
{
    return shownClass;
}

void ClearShownClass() noexcept
{
    shownClass = -1;
}

} // namespace rerevved::naval_air_upgrade
