#include "naval_city_attack_rules.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <utility>

namespace rerevved::naval_city_attack
{
namespace
{

std::shared_mutex registryMutex;
std::vector<Rule> registry;
std::atomic<bool> published{ false };

constexpr uint32_t kUnitTable        = 0x830F2BF0;
constexpr uint32_t kUnitStride       = 0x54;
constexpr uint32_t kUnitsPerPlayer   = 256;
constexpr uint32_t kPlayerCount      = 8;
constexpr uint32_t kUnitReadSize     = 0x20;
constexpr uint32_t kDefinitionTable  = 0x82F700D8;
constexpr uint32_t kDefinitionStride = 148;
constexpr uint32_t kDefinitionFlags  = 0x50;
constexpr int32_t  kLastUnitType     = 37;
constexpr uint32_t kTileFlagPlane    = 0x8312A608;
constexpr uint32_t kTileOwnerPlane   = 0x830E6850;
constexpr uint32_t kTileStride       = 40;
constexpr uint32_t kMapWidth         = 0x82F77364;
constexpr uint32_t kMapHeight        = 0x82F77448;
constexpr uint32_t kUnitDeadBit      = 0x80000000;
constexpr uint32_t kPlayerCountWord  = 0x82F700AC;
constexpr uint32_t kCurrentPlayer    = 0x8312B8E8;
constexpr uint32_t kSelectedUnit     = 0x8312B8EC;
constexpr uint32_t kUnitCache        = 0x830E33A8;
constexpr uint32_t kMoveCommand      = 17;
constexpr uint32_t kNoUnit           = 0xFFFFFFFF;

thread_local uint32_t forcedUnit = kNoUnit;

constexpr uint32_t kAttackerPlayer = 1572;
constexpr uint32_t kAttackerSlot   = 1580;
constexpr uint32_t kDefenderPlayer = 1596;
constexpr uint32_t kDefenderSlot   = 1604;
constexpr uint32_t kFrameExtent    = kDefenderSlot + 4;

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

bool validPlayer(int32_t player, int32_t count = static_cast<int32_t>(kPlayerCount))
{
    return player >= 0 && player < count;
}

bool validType(int32_t type)
{
    return type >= 0 && type <= kLastUnitType;
}

uint16_t u16(const uint8_t* bytes)
{
    return static_cast<uint16_t>((uint16_t{ bytes[0] } << 8) | bytes[1]);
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

bool readSignedWord(World& world, uint32_t address, int32_t& value)
{
    uint32_t bits = 0;
    if (!readWord(world, address, bits))
    {
        return false;
    }
    value = std::bit_cast<int32_t>(bits);
    return true;
}

bool readUnit(World& world, int32_t player, uint32_t slot, UnitRecord& unit)
{
    if (!validPlayer(player) || slot >= kUnitsPerPlayer)
    {
        return false;
    }
    uint8_t bytes[kUnitReadSize]{};
    if (!world.Read(kUnitTable + kUnitStride * (kUnitsPerPlayer * static_cast<uint32_t>(player) + slot), bytes, sizeof(bytes)))
    {
        return false;
    }
    unit.owner = std::bit_cast<int8_t>(bytes[0]);
    unit.type  = std::bit_cast<int8_t>(bytes[1]);
    unit.state = u32(bytes + 0xC);
    unit.x     = std::bit_cast<int16_t>(u16(bytes + 0x1C));
    unit.y     = std::bit_cast<int16_t>(u16(bytes + 0x1E));
    return true;
}

bool readDefinitionFlags(World& world, int32_t type, uint32_t& flags)
{
    return validType(type) && readWord(world, kDefinitionTable + kDefinitionStride * static_cast<uint32_t>(type) + kDefinitionFlags, flags);
}

bool tileIndex(World& world, int32_t x, int32_t y, uint32_t& index)
{
    int32_t width  = 0;
    int32_t height = 0;
    if (!readSignedWord(world, kMapWidth, width) || !readSignedWord(world, kMapHeight, height) ||
        x < 0 || y < 0 || x >= width || y >= height)
    {
        return false;
    }
    index = kTileStride * static_cast<uint32_t>(x) + static_cast<uint32_t>(y);
    return true;
}

bool readTileFlags(World& world, uint32_t index, uint16_t& flags)
{
    uint8_t bytes[2]{};
    if (!world.Read(kTileFlagPlane + 2 * index, bytes, sizeof(bytes)))
    {
        return false;
    }
    flags = u16(bytes);
    return true;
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

bool GateCandidate(const GateInput& input) noexcept
{
    return input.enabled && input.nativeResult == 0 && (input.actorFlags & kShipFlag) != 0 &&
           (input.tileFlags & kTileCity) != 0 && (input.tileFlags & kTileBlocked) == 0 &&
           input.playerCount >= 1 && input.playerCount <= static_cast<int32_t>(kPlayerCount) &&
           validPlayer(input.tileOwner, input.playerCount) && validPlayer(input.actingPlayer, input.playerCount) &&
           input.tileOwner != input.actingPlayer;
}

int32_t DecideGate(const GateInput& input) noexcept
{
    return GateCandidate(input) && input.occupancy == Occupancy::TileOwner ? 1 : input.nativeResult;
}

bool IsLiveOccupant(const UnitRecord& unit, int32_t owner, int32_t x, int32_t y) noexcept
{
    return validPlayer(owner) && unit.owner == owner && validType(unit.type) &&
           (unit.state & kUnitDeadBit) == 0 && unit.x == x && unit.y == y;
}

bool IsLookupMatch(const UnitRecord& unit, int32_t x, int32_t y) noexcept
{
    return unit.owner != -1 && unit.type != -1 && (unit.state & kUnitDeadBit) == 0 && unit.x == x && unit.y == y;
}

void Observe(OccupancyScan& scan, int32_t block, const UnitRecord& unit, int32_t tileOwner, int32_t x, int32_t y) noexcept
{
    if (!IsLookupMatch(unit, x, y))
    {
        return;
    }
    if (block == tileOwner && IsLiveOccupant(unit, tileOwner, x, y))
    {
        scan.tileOwner = true;
    }
    else
    {
        scan.foreign = true;
    }
}

Occupancy Classify(const OccupancyScan& scan) noexcept
{
    if (scan.foreign)
    {
        return Occupancy::Mixed;
    }
    return scan.tileOwner ? Occupancy::TileOwner : Occupancy::None;
}

bool StrengthApplies(bool enabled, uint32_t attackerFlags, uint16_t defenderTileFlags) noexcept
{
    return enabled && (attackerFlags & kShipFlag) != 0 && (defenderTileFlags & kTileCity) != 0;
}

int32_t AttackerSupport(bool applies, int32_t nativeSupport) noexcept
{
    return applies ? 0 : nativeSupport;
}

uint32_t UnitOffset(int32_t player, int32_t slot) noexcept
{
    if (player < 0 || player >= static_cast<int32_t>(kPlayerCount) || slot < 0 || slot >= static_cast<int32_t>(kUnitsPerPlayer))
    {
        return UINT32_MAX;
    }
    return kUnitStride * (kUnitsPerPlayer * static_cast<uint32_t>(player) + static_cast<uint32_t>(slot));
}

int32_t GateResult(World& world, uint32_t unitOffset, int32_t x, int32_t y, int32_t nativeResult)
{
    if (!IsEnabled() || nativeResult != 0)
    {
        return nativeResult;
    }
    constexpr uint32_t playerStride = kUnitStride * kUnitsPerPlayer;
    if (unitOffset % kUnitStride != 0 || unitOffset >= playerStride * kPlayerCount)
    {
        return nativeResult;
    }
    const auto player = static_cast<int32_t>(unitOffset / playerStride);
    const auto slot   = (unitOffset % playerStride) / kUnitStride;
    UnitRecord actor{};
    uint32_t   flags = 0;
    // A Galley (type 20) carries no weapon that reaches a city and stays native.
    constexpr int32_t kGalley = 20;
    if (!readUnit(world, player, slot, actor) || actor.owner != player || actor.type == kGalley || !readDefinitionFlags(world, actor.type, flags))
    {
        return nativeResult;
    }
    uint32_t index     = 0;
    uint16_t tileFlags = 0;
    uint8_t  owner     = 0;
    if (!tileIndex(world, x, y, index) || !readTileFlags(world, index, tileFlags) || !world.Read(kTileOwnerPlane + index, &owner, 1))
    {
        return nativeResult;
    }
    int32_t count = 0;
    if (!readSignedWord(world, kPlayerCountWord, count) || count < 1 || count > static_cast<int32_t>(kPlayerCount))
    {
        return nativeResult;
    }
    GateInput input{ true, nativeResult, flags, tileFlags, std::bit_cast<int8_t>(owner), player, count, Occupancy::None };
    if (!GateCandidate(input))
    {
        return nativeResult;
    }
    // The native lookup reports one player for the whole tile, so every active player
    // block is scanned and any unreadable record keeps the native result.
    OccupancyScan scan;
    for (int32_t block = 0; block < count && !scan.foreign; ++block)
    {
        for (uint32_t occupant = 0; occupant < kUnitsPerPlayer; ++occupant)
        {
            UnitRecord unit{};
            if (!readUnit(world, block, occupant, unit))
            {
                return nativeResult;
            }
            Observe(scan, block, unit, input.tileOwner, x, y);
        }
    }
    input.occupancy        = Classify(scan);
    const int32_t decision = DecideGate(input);
    // A forced gate must stay refusable at the Move submit.
    return decision != nativeResult && !CanRefuseMove(world, unitOffset) ? nativeResult : decision;
}

void NoteGateForced(uint32_t unitOffset) noexcept
{
    forcedUnit = unitOffset;
}

void ClearGateForced() noexcept
{
    forcedUnit = kNoUnit;
}

bool CanRefuseMove(World& world, uint32_t unitOffset)
{
    constexpr uint32_t playerStride = kUnitStride * kUnitsPerPlayer;
    if (unitOffset % kUnitStride != 0 || unitOffset >= playerStride * kPlayerCount)
    {
        return false;
    }
    const uint32_t address = kUnitTable + unitOffset;
    const uint32_t cache   = kUnitCache + 4 * (unitOffset / playerStride);
    int32_t        current = 0;
    return world.Writable(address + 2, 1) && world.Writable(address + 0xC, 4) && world.Writable(address + 0x22, 2) &&
           world.Writable(kSelectedUnit, 4) && world.Writable(cache, 4) && readSignedWord(world, kCurrentPlayer, current);
}

bool RefuseForcedMove(World& world, uint32_t command, int32_t player, int32_t slot)
{
    const uint32_t noted = std::exchange(forcedUnit, kNoUnit);
    if (noted == kNoUnit || command != kMoveCommand || !validPlayer(player) || slot < 0 || slot >= static_cast<int32_t>(kUnitsPerPlayer))
    {
        return false;
    }
    const uint32_t address = kUnitTable + kUnitStride * (kUnitsPerPlayer * static_cast<uint32_t>(player) + static_cast<uint32_t>(slot));
    if (noted != address - kUnitTable)
    {
        return false;
    }
    // A write that fails is skipped, which can leave the unit marked busy but never lets
    // the ship move. Budget, command and selection change only once the busy bit (0x8000)
    // is released, so a unit that stays busy also stays selected with its budget.
    uint32_t flags    = 0;
    uint8_t  busyByte = 0;
    if (!readWord(world, address + 0xC, flags) || !world.Read(address + 0xE, &busyByte, 1))
    {
        return true;
    }
    busyByte &= 0x7F;
    if (!world.Write(address + 0xE, &busyByte, 1))
    {
        return true;
    }
    if ((flags & 1) == 0)
    {
        constexpr uint8_t  zero      = 0;
        constexpr uint8_t  pending[] = { 0xFF, 0xFF };
        constexpr uint32_t minusOne  = 0xFFFFFFFF;
        const uint32_t     cache     = kUnitCache + 4 * static_cast<uint32_t>(player);
        int32_t            current   = 0;
        int32_t            selected  = 0;
        int32_t            cached    = 0;
        world.Write(address + 2, &zero, 1);
        world.Write(address + 0x22, pending, 2);
        if (readSignedWord(world, kCurrentPlayer, current) && readSignedWord(world, kSelectedUnit, selected) && current == player && selected == slot)
        {
            world.Write(kSelectedUnit, &minusOne, 4);
        }
        if (readSignedWord(world, cache, cached) && cached == slot)
        {
            world.Write(cache, &minusOne, 4);
        }
    }
    return true;
}

bool FrameStrengthApplies(World& world, uint32_t frame)
{
    if (!IsEnabled() || frame < 0x10000 || frame > UINT32_MAX - kFrameExtent)
    {
        return false;
    }
    int32_t attackerPlayer = 0;
    int32_t attackerSlot   = 0;
    int32_t defenderPlayer = 0;
    int32_t defenderSlot   = 0;
    if (!readSignedWord(world, frame + kAttackerPlayer, attackerPlayer) || !readSignedWord(world, frame + kAttackerSlot, attackerSlot) ||
        !readSignedWord(world, frame + kDefenderPlayer, defenderPlayer) || !readSignedWord(world, frame + kDefenderSlot, defenderSlot) ||
        attackerSlot < 0 || defenderSlot < 0)
    {
        return false;
    }
    UnitRecord attacker{};
    UnitRecord defender{};
    uint32_t   flags     = 0;
    uint32_t   index     = 0;
    uint16_t   tileFlags = 0;
    if (!readUnit(world, attackerPlayer, static_cast<uint32_t>(attackerSlot), attacker) || attacker.owner != attackerPlayer ||
        !readDefinitionFlags(world, attacker.type, flags) ||
        !readUnit(world, defenderPlayer, static_cast<uint32_t>(defenderSlot), defender) || defender.owner != defenderPlayer ||
        !tileIndex(world, defender.x, defender.y, index) || !readTileFlags(world, index, tileFlags))
    {
        return false;
    }
    return StrengthApplies(true, flags, tileFlags);
}

} // namespace rerevved::naval_city_attack
