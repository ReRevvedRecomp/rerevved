#include "unit_stealth_rules.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>

namespace rerevved::unit_stealth
{
namespace
{

namespace naval = naval_city_attack;

std::shared_mutex registryMutex;
std::vector<Rule> registry;
// Hidden types in the low word and detector types in the high word, so a hook reads both from
// one rule set.
std::atomic<uint64_t>                effectiveMasks{ 0 };
std::array<std::atomic<uint8_t>, 32> effectiveMovement{};

constexpr uint32_t kUnitTable       = 0x830F2BF0;
constexpr uint32_t kUnitStride      = 0x54;
constexpr uint32_t kUnitsPerPlayer  = 256;
constexpr uint32_t kPlayerCount     = 8;
constexpr uint32_t kUnitReadSize    = 0x20;
constexpr uint32_t kMaskOffset      = 0x18;
constexpr uint32_t kDeadBit         = 0x80000000;
constexpr uint32_t kKeepMasks       = 0x830E9060;
constexpr uint32_t kTileFlagPlane   = 0x8312A608;
constexpr uint32_t kTerritoryPlane  = 0x830E8790;
constexpr uint32_t kTileStride      = 40;
constexpr uint32_t kMapWidth        = 0x82F77364;
constexpr uint32_t kMapHeight       = 0x82F77448;
constexpr uint32_t kPlayerCountWord = 0x82F700AC;
constexpr int32_t  kUnitRange       = 1;
constexpr int32_t  kDetectorRange   = 2;
constexpr int32_t  kCityRange       = 1;

struct Unit
{
    int32_t  owner;
    int32_t  type;
    uint32_t state;
    int32_t  x;
    int32_t  y;
    uint16_t mask;
};

struct Map
{
    int32_t width;
    int32_t height;
};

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

uint16_t u16(const uint8_t* bytes)
{
    return static_cast<uint16_t>((uint16_t{ bytes[0] } << 8) | bytes[1]);
}

uint32_t u32(const uint8_t* bytes)
{
    return (uint32_t{ bytes[0] } << 24) | (uint32_t{ bytes[1] } << 16) | (uint32_t{ bytes[2] } << 8) | bytes[3];
}

bool readSignedWord(World& world, uint32_t address, int32_t& value)
{
    uint8_t bytes[4]{};
    if (!world.Read(address, bytes, sizeof(bytes)))
    {
        return false;
    }
    value = std::bit_cast<int32_t>(u32(bytes));
    return true;
}

bool readMap(World& world, Map& map)
{
    return readSignedWord(world, kMapWidth, map.width) && readSignedWord(world, kMapHeight, map.height) && map.width >= 1 && map.height >= 1;
}

Unit parseUnit(const uint8_t* bytes)
{
    Unit unit{};
    unit.owner = std::bit_cast<int8_t>(bytes[0]);
    unit.type  = std::bit_cast<int8_t>(bytes[1]);
    unit.state = u32(bytes + 0xC);
    unit.mask  = u16(bytes + kMaskOffset);
    unit.x     = std::bit_cast<int16_t>(u16(bytes + 0x1C));
    unit.y     = std::bit_cast<int16_t>(u16(bytes + 0x1E));
    return unit;
}

bool readBlock(World& world, int32_t player, std::array<Unit, kUnitsPerPlayer>& units)
{
    std::array<uint8_t, kUnitsPerPlayer * kUnitStride> bytes{};
    if (player < 0 || player >= static_cast<int32_t>(kPlayerCount) ||
        !world.Read(kUnitTable + kUnitStride * kUnitsPerPlayer * static_cast<uint32_t>(player), bytes.data(), static_cast<uint32_t>(bytes.size())))
    {
        return false;
    }
    for (uint32_t slot = 0; slot < kUnitsPerPlayer; ++slot)
    {
        units[slot] = parseUnit(bytes.data() + kUnitStride * slot);
    }
    return true;
}

bool liveIn(const Unit& unit, int32_t block)
{
    return unit.owner == block && (unit.state & kDeadBit) == 0;
}

// The native map wraps x modulo its width and bounds y.
bool within(const Map& map, int32_t fromX, int32_t fromY, int32_t x, int32_t y, int32_t range)
{
    if (fromX < 0 || fromX >= map.width || x < 0 || x >= map.width)
    {
        return false;
    }
    const int32_t dx = (x - fromX + map.width) % map.width;
    return std::min(dx, map.width - dx) <= range && std::abs(y - fromY) <= range;
}

bool tileFlags(World& world, uint32_t index, uint16_t& flags)
{
    uint8_t bytes[2]{};
    if (!world.Read(kTileFlagPlane + 2 * index, bytes, sizeof(bytes)))
    {
        return false;
    }
    flags = u16(bytes);
    return true;
}

bool tileIndex(const Map& map, int32_t x, int32_t y, uint32_t& index)
{
    if (x < 0 || y < 0 || x >= map.width || y >= map.height)
    {
        return false;
    }
    index = kTileStride * static_cast<uint32_t>(x) + static_cast<uint32_t>(y);
    return true;
}

enum class Seen
{
    No,
    Yes,
    // A failed read keeps the native visibility.
    Unknown,
};

Seen cityOwnedNear(World& world, const Map& map, int32_t player, const Unit& hidden)
{
    for (int32_t dx = -kCityRange; dx <= kCityRange; ++dx)
    {
        for (int32_t dy = -kCityRange; dy <= kCityRange; ++dy)
        {
            uint32_t index = 0;
            if (!tileIndex(map, (hidden.x + dx + map.width) % map.width, hidden.y + dy, index))
            {
                continue;
            }
            uint16_t flags = 0;
            uint8_t  owner = 0;
            if (!tileFlags(world, index, flags) || !world.Read(kTerritoryPlane + index, &owner, 1))
            {
                return Seen::Unknown;
            }
            if ((flags & naval::kTileCity) != 0 && std::bit_cast<int8_t>(owner) == player)
            {
                return Seen::Yes;
            }
        }
    }
    return Seen::No;
}

Seen detects(World& world, const Map& map, int32_t player, const Unit& hidden, uint32_t detectorMask)
{
    std::array<Unit, kUnitsPerPlayer> units;
    if (!readBlock(world, player, units))
    {
        return Seen::Unknown;
    }
    for (const auto& unit : units)
    {
        if (!liveIn(unit, player) || unit.type < 0)
        {
            continue;
        }
        if (within(map, hidden.x, hidden.y, unit.x, unit.y, kUnitRange) ||
            (UnitSelected(detectorMask, unit.type) && within(map, hidden.x, hidden.y, unit.x, unit.y, kDetectorRange)))
        {
            return Seen::Yes;
        }
    }
    return cityOwnedNear(world, map, player, hidden);
}

} // namespace

bool IsEnabled() noexcept
{
    return EffectiveUnitMask() != 0;
}

uint32_t EffectiveUnitMask() noexcept
{
    return static_cast<uint32_t>(effectiveMasks.load(std::memory_order_acquire));
}

uint32_t EffectiveDetectorMask() noexcept
{
    return static_cast<uint32_t>(effectiveMasks.load(std::memory_order_acquire) >> 32);
}

size_t RuleCount()
{
    std::shared_lock lock(registryMutex);
    return registry.size();
}

int32_t NormalizeRequest(const Rule* rule, Rule& normalized) noexcept
{
    if (!rule || rule->structSize < sizeof(Rule) || !validId(rule->providerId) || !validId(rule->ruleId) ||
        rule->unitMask == 0 || (rule->unitMask & ~kSupportedUnitMask) != 0 || (rule->detectorMask & ~kSupportedUnitMask) != 0 ||
        rule->movement < 0 || rule->movement > kMaxMovement)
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
    uint32_t                units     = 0;
    uint32_t                detectors = 0;
    std::array<uint8_t, 32> movement{};
    for (const auto& rule : registry)
    {
        units |= rule.unitMask;
        detectors |= rule.detectorMask;
        for (uint32_t type = 0; type < movement.size(); ++type)
        {
            if (UnitSelected(rule.unitMask, static_cast<int32_t>(type)))
            {
                movement[type] = std::max(movement[type], static_cast<uint8_t>(rule.movement));
            }
        }
    }
    for (size_t type = 0; type < movement.size(); ++type)
    {
        effectiveMovement[type].store(movement[type], std::memory_order_release);
    }
    effectiveMasks.store((uint64_t{ detectors } << 32) | units, std::memory_order_release);
}

void ResetForTests()
{
    std::unique_lock lock(registryMutex);
    registry.clear();
    for (auto& movement : effectiveMovement)
    {
        movement.store(0, std::memory_order_release);
    }
    effectiveMasks.store(0, std::memory_order_release);
}

bool UnitSelected(uint32_t mask, int32_t type) noexcept
{
    return type >= 0 && type < 32 && ((mask >> type) & 1u) != 0;
}

int32_t MovementBonus(int32_t type) noexcept
{
    if (type < 0 || type >= 32 || !UnitSelected(EffectiveUnitMask(), type))
    {
        return 0;
    }
    return effectiveMovement[static_cast<size_t>(type)].load(std::memory_order_acquire);
}

bool ApplyVisibilityMask(World& world, uint32_t maskAddress)
{
    const uint64_t masks      = effectiveMasks.load(std::memory_order_acquire);
    const uint32_t hiddenMask = static_cast<uint32_t>(masks);
    if (hiddenMask == 0 || maskAddress < kUnitTable + kMaskOffset)
    {
        return false;
    }
    const uint32_t offset = maskAddress - kMaskOffset - kUnitTable;
    if (offset % kUnitStride != 0 || offset / kUnitStride >= kUnitsPerPlayer * kPlayerCount)
    {
        return false;
    }
    uint8_t bytes[kUnitReadSize]{};
    if (!world.Read(maskAddress - kMaskOffset, bytes, sizeof(bytes)))
    {
        return false;
    }
    const Unit    unit  = parseUnit(bytes);
    const int32_t block = static_cast<int32_t>(offset / kUnitStride / kUnitsPerPlayer);
    if (!liveIn(unit, block) || !UnitSelected(hiddenMask, unit.type))
    {
        return false;
    }
    uint8_t keepBytes[2]{};
    Map     map{};
    if (!world.Read(kKeepMasks + 2 * static_cast<uint32_t>(unit.owner), keepBytes, sizeof(keepBytes)) || !readMap(world, map))
    {
        return false;
    }
    const uint16_t keep     = u16(keepBytes);
    const uint32_t detector = static_cast<uint32_t>(masks >> 32);
    uint16_t       cleared  = 0;
    for (int32_t player = 0; player < static_cast<int32_t>(kPlayerCount); ++player)
    {
        const uint16_t bit = static_cast<uint16_t>(1u << player);
        if (player != unit.owner && (unit.mask & bit) != 0 && (keep & bit) == 0 &&
            detects(world, map, player, unit, detector) == Seen::No)
        {
            cleared |= bit;
        }
    }
    if (cleared == 0)
    {
        return false;
    }
    const uint16_t updated    = static_cast<uint16_t>(unit.mask & ~cleared);
    const uint8_t  written[2] = { static_cast<uint8_t>(updated >> 8), static_cast<uint8_t>(updated) };
    return world.Write(maskAddress, written, sizeof(written));
}

bool HidesTileFromCursor(World& world, int32_t x, int32_t y, int32_t cursorPlayer)
{
    const uint32_t hiddenMask = EffectiveUnitMask();
    Map            map{};
    int32_t        count = 0;
    uint32_t       index = 0;
    uint16_t       flags = 0;
    if (hiddenMask == 0 || cursorPlayer < 0 || cursorPlayer >= static_cast<int32_t>(kPlayerCount) || !readMap(world, map) ||
        !tileIndex(map, x, y, index) || !tileFlags(world, index, flags) || (flags & naval::kTileCity) != 0 ||
        !readSignedWord(world, kPlayerCountWord, count) || count < 1 || count > static_cast<int32_t>(kPlayerCount))
    {
        return false;
    }
    const uint16_t cursorBit = static_cast<uint16_t>(1u << cursorPlayer);
    bool           found     = false;
    for (int32_t block = 0; block < count; ++block)
    {
        std::array<Unit, kUnitsPerPlayer> units;
        if (!readBlock(world, block, units))
        {
            return false;
        }
        for (const auto& unit : units)
        {
            // The native lookup counts a record outside its owner's block, which stays native.
            if (unit.owner == -1 || unit.type == -1 || (unit.state & kDeadBit) != 0 || unit.x != x || unit.y != y)
            {
                continue;
            }
            if (!liveIn(unit, block) || !UnitSelected(hiddenMask, unit.type) || unit.owner == cursorPlayer || (unit.mask & cursorBit) != 0)
            {
                return false;
            }
            found = true;
        }
    }
    return found;
}

} // namespace rerevved::unit_stealth
