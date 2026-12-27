#include "shore_ship_attack_rules.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>

namespace rerevved::shore_ship_attack
{
namespace
{

namespace naval = naval_city_attack;

std::shared_mutex     registryMutex;
std::vector<Rule>     registry;
std::atomic<uint32_t> effectiveMask{ 0 };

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
constexpr uint32_t kTerrainPlane     = 0x8312B288;
constexpr uint32_t kTileStride       = 40;
constexpr uint32_t kMapWidth         = 0x82F77364;
constexpr uint32_t kMapHeight        = 0x82F77448;
constexpr uint32_t kPlayerCountWord  = 0x82F700AC;
constexpr uint32_t kFrameFlagPlane   = 156;
constexpr uint32_t kFrameTileIndex   = 220;
constexpr uint32_t kFrameExtent      = kFrameTileIndex + 4;
constexpr uint32_t kAttackerPlayer   = 1572;
constexpr uint32_t kAttackerSlot     = 1580;
constexpr uint32_t kDefenderPlayer   = 1596;
constexpr uint32_t kDefenderSlot     = 1604;
constexpr uint32_t kBattleExtent     = kDefenderSlot + 4;
constexpr uint32_t kAttackText       = 336;
constexpr uint32_t kTextSize         = 256;
// The resolver appends its own lines after the weighted attack.
constexpr uint32_t kTextReserve   = 96;
constexpr char     kHalvingLine[] = "Ship Attack -50%\n";
constexpr uint8_t  kSea           = 0;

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

bool readUnit(World& world, int32_t player, uint32_t slot, naval::UnitRecord& unit)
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

// The native map wraps x modulo its width and bounds y.
bool adjacent(World& world, int32_t fromX, int32_t fromY, int32_t x, int32_t y)
{
    int32_t width = 0;
    if (!readSignedWord(world, kMapWidth, width) || width < 1 || fromX < 0 || fromX >= width || x < 0 || x >= width)
    {
        return false;
    }
    const int32_t dx = (x - fromX + width) % width;
    const int32_t dy = y - fromY;
    return (dx <= 1 || dx == width - 1) && dy >= -1 && dy <= 1 && (dx != 0 || dy != 0);
}

// The native gate refuses the first and last rows before it reads the tile.
bool inGateRows(World& world, int32_t y)
{
    int32_t height = 0;
    return readSignedWord(world, kMapHeight, height) && y >= 1 && y < height - 1;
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

bool readTerrain(World& world, uint32_t index, uint8_t& terrain)
{
    return world.Read(kTerrainPlane + index, &terrain, 1);
}

bool splitOffset(uint32_t unitOffset, int32_t& player, uint32_t& slot)
{
    constexpr uint32_t playerStride = kUnitStride * kUnitsPerPlayer;
    if (unitOffset % kUnitStride != 0 || unitOffset >= playerStride * kPlayerCount)
    {
        return false;
    }
    player = static_cast<int32_t>(unitOffset / playerStride);
    slot   = (unitOffset % playerStride) / kUnitStride;
    return true;
}

bool readActor(World& world, uint32_t unitOffset, int32_t& player, naval::UnitRecord& actor, uint32_t& flags)
{
    uint32_t slot = 0;
    return splitOffset(unitOffset, player, slot) && readUnit(world, player, slot, actor) && actor.owner == player &&
           readDefinitionFlags(world, actor.type, flags);
}

// A record the native lookup counts outside its owner's block is ambiguous.
bool scanShipOwner(World& world, int32_t count, int32_t x, int32_t y, int32_t& owner)
{
    int32_t found    = -1;
    bool    shipSeen = false;
    for (int32_t block = 0; block < count; ++block)
    {
        for (uint32_t slot = 0; slot < kUnitsPerPlayer; ++slot)
        {
            naval::UnitRecord unit{};
            if (!readUnit(world, block, slot, unit))
            {
                return false;
            }
            if (!naval::IsLookupMatch(unit, x, y))
            {
                continue;
            }
            uint32_t flags = 0;
            if (!naval::IsLiveOccupant(unit, block, x, y) || (found != -1 && found != block) || !readDefinitionFlags(world, unit.type, flags))
            {
                return false;
            }
            found = block;
            shipSeen |= (flags & naval::kShipFlag) != 0;
        }
    }
    owner = found;
    return shipSeen;
}

int32_t decide(World& world, uint32_t unitOffset, int32_t x, int32_t y)
{
    int32_t           player = 0;
    naval::UnitRecord actor{};
    uint32_t          flags = 0;
    if (!readActor(world, unitOffset, player, actor, flags) || !naval::IsLiveOccupant(actor, player, actor.x, actor.y) ||
        !UnitSelected(EffectiveUnitMask(), actor.type) || (flags & kNotLandFlags) != 0 || !adjacent(world, actor.x, actor.y, x, y))
    {
        return 0;
    }
    uint32_t targetIndex   = 0;
    uint8_t  targetTerrain = 0xFF;
    uint16_t tileFlags     = 0;
    if (!inGateRows(world, y) || !tileIndex(world, x, y, targetIndex) || !readTerrain(world, targetIndex, targetTerrain) || targetTerrain != kSea ||
        !readTileFlags(world, targetIndex, tileFlags) || (tileFlags & (naval::kTileCity | naval::kTileBlocked)) != 0)
    {
        return 0;
    }
    int32_t count = 0;
    int32_t owner = -1;
    if (!readSignedWord(world, kPlayerCountWord, count) || count < 1 || count > static_cast<int32_t>(kPlayerCount) ||
        !validPlayer(player, count) || !scanShipOwner(world, count, x, y, owner) || !validPlayer(owner, count) || owner == player)
    {
        return 0;
    }
    return 1;
}

} // namespace

bool IsEnabled() noexcept
{
    return effectiveMask.load(std::memory_order_acquire) != 0;
}

uint32_t EffectiveUnitMask() noexcept
{
    return effectiveMask.load(std::memory_order_acquire);
}

size_t RuleCount()
{
    std::shared_lock lock(registryMutex);
    return registry.size();
}

int32_t NormalizeRequest(const Rule* rule, Rule& normalized) noexcept
{
    if (!rule || rule->structSize < sizeof(Rule) || !validId(rule->providerId) || !validId(rule->ruleId) ||
        rule->unitMask == 0 || (rule->unitMask & ~kSupportedUnitMask) != 0)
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
    uint32_t mask = 0;
    for (const auto& rule : registry)
    {
        mask |= rule.unitMask;
    }
    effectiveMask.store(mask, std::memory_order_release);
}

void ResetForTests()
{
    std::unique_lock lock(registryMutex);
    registry.clear();
    effectiveMask.store(0, std::memory_order_release);
}

bool UnitSelected(uint32_t mask, int32_t type) noexcept
{
    return type >= 0 && type < 32 && ((mask >> type) & 1u) != 0;
}

int32_t GateResult(World& world, uint32_t unitOffset, int32_t x, int32_t y, int32_t nativeResult)
{
    if (!IsEnabled() || nativeResult != 0)
    {
        return nativeResult;
    }
    // A forced gate must stay refusable at the Move submit.
    return decide(world, unitOffset, x, y) == 1 && naval::CanRefuseMove(world, unitOffset) ? 1 : nativeResult;
}

namespace
{

bool seaTarget(World& world, uint32_t attackerOffset, uint32_t defenderOffset, bool requireShip)
{
    int32_t           attackerPlayer = 0;
    int32_t           defenderPlayer = 0;
    naval::UnitRecord attacker{};
    naval::UnitRecord defender{};
    uint32_t          attackerFlags   = 0;
    uint32_t          defenderFlags   = 0;
    uint32_t          defenderIndex   = 0;
    uint8_t           defenderTerrain = 0xFF;
    return readActor(world, attackerOffset, attackerPlayer, attacker, attackerFlags) &&
           naval::IsLiveOccupant(attacker, attackerPlayer, attacker.x, attacker.y) && UnitSelected(EffectiveUnitMask(), attacker.type) &&
           (attackerFlags & kNotLandFlags) == 0 && readActor(world, defenderOffset, defenderPlayer, defender, defenderFlags) && defenderPlayer != attackerPlayer &&
           naval::IsLiveOccupant(defender, defenderPlayer, defender.x, defender.y) && (!requireShip || (defenderFlags & naval::kShipFlag) != 0) &&
           tileIndex(world, defender.x, defender.y, defenderIndex) && readTerrain(world, defenderIndex, defenderTerrain) && defenderTerrain == kSea;
}

} // namespace

bool AllowsShipTarget(World& world, uint32_t attackerOffset, uint32_t defenderOffset)
{
    return IsEnabled() && seaTarget(world, attackerOffset, defenderOffset, true);
}

bool FrameHalvesAttacker(World& world, uint32_t frame)
{
    if (!IsEnabled() || frame < 0x10000 || frame > UINT32_MAX - kBattleExtent)
    {
        return false;
    }
    int32_t attackerPlayer = 0;
    int32_t attackerSlot   = 0;
    int32_t defenderPlayer = 0;
    int32_t defenderSlot   = 0;
    return readSignedWord(world, frame + kAttackerPlayer, attackerPlayer) && readSignedWord(world, frame + kAttackerSlot, attackerSlot) &&
           readSignedWord(world, frame + kDefenderPlayer, defenderPlayer) && readSignedWord(world, frame + kDefenderSlot, defenderSlot) &&
           seaTarget(world, naval::UnitOffset(attackerPlayer, attackerSlot), naval::UnitOffset(defenderPlayer, defenderSlot), false);
}

int32_t HalveWeightedAttack(int32_t weighted) noexcept
{
    return weighted / 2;
}

bool AppendHalvingLine(World& world, uint32_t frame)
{
    if (frame > UINT32_MAX - (kAttackText + kTextSize))
    {
        return false;
    }
    uint8_t text[kTextSize]{};
    if (!world.Read(frame + kAttackText, text, kTextSize))
    {
        return false;
    }
    const auto*    nul    = static_cast<const uint8_t*>(std::memchr(text, 0, kTextSize));
    const uint32_t length = sizeof(kHalvingLine);
    if (nul == nullptr)
    {
        return false;
    }
    const auto end = static_cast<uint32_t>(nul - text);
    return end + length <= kTextSize - kTextReserve && world.Write(frame + kAttackText + end, kHalvingLine, length);
}

bool SkipAdvance(World& world, uint32_t frame, uint32_t attackerOffset)
{
    if (!IsEnabled() || frame < 0x10000 || frame > UINT32_MAX - kFrameExtent)
    {
        return false;
    }
    uint32_t plane = 0;
    uint32_t index = 0;
    if (!readWord(world, frame + kFrameFlagPlane, plane) || plane != kTileFlagPlane || !readWord(world, frame + kFrameTileIndex, index))
    {
        return false;
    }
    int32_t           player = 0;
    naval::UnitRecord attacker{};
    uint32_t          flags   = 0;
    uint32_t          checked = 0;
    uint8_t           terrain = 0xFF;
    // The round trip proves the frame index is a tile of the map.
    return readActor(world, attackerOffset, player, attacker, flags) && (flags & kNotLandFlags) == 0 &&
           tileIndex(world, static_cast<int32_t>(index / kTileStride), static_cast<int32_t>(index % kTileStride), checked) && checked == index &&
           readTerrain(world, index, terrain) && terrain == kSea;
}

} // namespace rerevved::shore_ship_attack
