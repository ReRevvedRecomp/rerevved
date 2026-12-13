#include "naval_city_attack_rules.h"
#include "registry_scope.hpp"
#include "shore_ship_attack_rules.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace rerevved::shore_ship_attack;
namespace naval             = rerevved::naval_city_attack;
namespace shore_ship_attack = rerevved::shore_ship_attack;

namespace
{

constexpr uint32_t kArcher      = 9;
constexpr uint32_t kCatapult    = 16;
constexpr uint32_t kGalleon     = 21;
constexpr uint32_t kWarrior     = 6;
constexpr uint32_t kArcherMask  = 1u << kArcher;
constexpr uint32_t kCatapultBit = 1u << kCatapult;

Rule rule(uint32_t mask = kArcherMask, const char* provider = "test.shore", const char* id = "shore-attack")
{
    Rule result{};
    result.structSize = sizeof(result);
    std::snprintf(result.providerId, sizeof(result.providerId), "%s", provider);
    std::snprintf(result.ruleId, sizeof(result.ruleId), "%s", id);
    result.unitMask = mask;
    return result;
}

int32_t publish(const Rule& request)
{
    Rule       normalized{};
    const auto status = NormalizeRequest(&request, normalized);
    if (status != 0)
    {
        return status;
    }
    auto              lock = AcquirePublicationLock();
    std::vector<Rule> candidate;
    size_t            offset = 0;
    const auto        result = BuildCandidate(std::span(&normalized, 1), candidate, offset);
    if (result == 0)
    {
        CommitCandidate(candidate);
    }
    return result;
}

int32_t replace(std::span<const Rule> requests, std::span<const Rule> removed, bool exclusive, size_t& offset)
{
    auto              lock = AcquirePublicationLock();
    std::vector<Rule> candidate;
    const auto        result = BuildCandidate(requests, candidate, offset, nullptr, removed, exclusive);
    if (result == 0)
    {
        CommitCandidate(candidate);
    }
    return result;
}

class Memory final : public World
{
public:
    std::map<uint32_t, uint8_t> bytes;
    std::set<uint32_t>          readOnly;
    int                         reads = 0;

    void word(uint32_t address, uint32_t value)
    {
        for (int i = 0; i < 4; ++i)
        {
            bytes[address + i] = static_cast<uint8_t>(value >> (24 - 8 * i));
        }
    }

    void half(uint32_t address, uint16_t value)
    {
        bytes[address]     = static_cast<uint8_t>(value >> 8);
        bytes[address + 1] = static_cast<uint8_t>(value);
    }

    static uint32_t unitAddress(uint32_t player, uint32_t slot)
    {
        return 0x830F2BF0 + 0x54 * (256 * player + slot);
    }

    void unit(uint32_t player, uint32_t slot, uint8_t owner, uint8_t type, uint32_t state, int16_t x, int16_t y)
    {
        const uint32_t address = unitAddress(player, slot);
        for (uint32_t i = 0; i < 0x54; ++i)
        {
            bytes[address + i] = 0;
        }
        bytes[address]     = owner;
        bytes[address + 1] = type;
        word(address + 0xC, state);
        half(address + 0x1C, static_cast<uint16_t>(x));
        half(address + 0x1E, static_cast<uint16_t>(y));
    }

    void emptyBlocks(uint32_t count)
    {
        for (uint32_t player = 0; player < count; ++player)
        {
            for (uint32_t slot = 0; slot < 256; ++slot)
            {
                unit(player, slot, 0xFF, 0xFF, 0x80000000, -1, -1);
            }
        }
    }

    void tile(int32_t x, int32_t y, uint16_t flags, uint8_t terrain)
    {
        const uint32_t index = 40 * static_cast<uint32_t>(x) + static_cast<uint32_t>(y);
        half(0x8312A608 + 2 * index, flags);
        bytes[0x8312B288 + index] = terrain;
    }

    void definition(uint32_t type, uint32_t flags)
    {
        word(0x82F700D8 + 148 * type + 0x50, flags);
    }

    bool Read(uint32_t address, void* out, uint32_t size) override
    {
        ++reads;
        auto* destination = static_cast<uint8_t*>(out);
        for (uint32_t i = 0; i < size; ++i)
        {
            const auto found = bytes.find(address + i);
            if (found == bytes.end())
            {
                return false;
            }
            destination[i] = found->second;
        }
        return true;
    }

    bool Writable(uint32_t address, uint32_t size) override
    {
        for (uint32_t i = 0; i < size; ++i)
        {
            if (!bytes.contains(address + i) || readOnly.contains(address + i))
            {
                return false;
            }
        }
        return true;
    }

    bool Write(uint32_t address, const void* data, uint32_t size) override
    {
        if (!Writable(address, size))
        {
            return false;
        }
        for (uint32_t i = 0; i < size; ++i)
        {
            bytes[address + i] = static_cast<const uint8_t*>(data)[i];
        }
        return true;
    }
};

constexpr uint32_t kActorOffset = 0x54 * (256 * 1 + 3);

constexpr uint32_t kPlayerCountWord   = 0x82F700AC;
constexpr uint32_t kCurrentPlayerWord = 0x8312B8E8;
constexpr uint32_t kSelectedWord      = 0x8312B8EC;
constexpr uint32_t kCacheBase         = 0x830E33A8;
constexpr uint32_t kFrame             = 0x40000000;

// Four active players on a 20 by 16 map. Player 1 slot 3 is an Archer (type 9) on land at
// (6, 5). Player 2 slot 9 is a Galleon (type 21) at the sea tile (7, 5). Terrain 0 is Sea.
Memory world(uint32_t players = 4)
{
    Memory memory;
    memory.word(kPlayerCountWord, players);
    memory.word(0x82F77364, 20);
    memory.word(0x82F77448, 16);
    memory.emptyBlocks(players);
    memory.word(kCurrentPlayerWord, 1);
    memory.word(kSelectedWord, 3);
    for (uint32_t player = 0; player < players; ++player)
    {
        memory.word(kCacheBase + 4 * player, player == 1 ? 3 : 0xFFFFFFFF);
    }
    memory.definition(kArcher, 0x40100);
    memory.definition(kCatapult, 0x40100);
    memory.definition(kWarrior, 0x40120);
    memory.definition(kGalleon, 0x1A);
    memory.unit(1, 3, 1, kArcher, 0, 6, 5);
    memory.unit(2, 9, 2, kGalleon, 0, 7, 5);
    memory.tile(6, 5, 0x0000, 2);
    memory.tile(7, 5, 0x0000, 0);
    memory.tile(5, 5, 0x0000, 2);
    return memory;
}

void attackFrame(Memory& memory, int32_t x, int32_t y)
{
    memory.word(kFrame + 156, 0x8312A608);
    memory.word(kFrame + 220, 40 * static_cast<uint32_t>(x) + static_cast<uint32_t>(y));
}

} // namespace

TEST_CASE("shore_ship_attack_rules", "[ctest][shore-ship-attack-rules][local-fast]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    REQUIRE_FALSE(IsEnabled());
    REQUIRE(RuleCount() == 0);
    REQUIRE(EffectiveUnitMask() == 0);

    SECTION("a request is validated and its tails are normalized")
    {
        Rule normalized{};
        REQUIRE(NormalizeRequest(nullptr, normalized) == kInvalidArgument);
        auto request       = rule();
        request.structSize = sizeof(Rule) - 1;
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule(kArcherMask, "", "shore-attack")), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule(kArcherMask, "test.shore", "Shore")), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule(kArcherMask, "-shore", "shore-attack")), normalized) == kInvalidArgument);
        request = rule();
        std::memset(request.ruleId, 'a', sizeof(request.ruleId));
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        request             = rule();
        request.reserved[4] = 1;
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);

        request            = rule();
        request.structSize = sizeof(Rule) + 16;
        std::memset(request.providerId + std::strlen(request.providerId) + 1, 'x', 64 - std::strlen(request.providerId) - 1);
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        const auto clean = rule();
        REQUIRE(std::memcmp(&normalized, &clean, sizeof(Rule)) == 0);
    }

    SECTION("the unit mask must select one or more supported units")
    {
        Rule normalized{};
        auto request = rule(0);
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        // Types 7 (unsupported), 0, 19 (ship) and 31 are outside the supported set.
        for (const uint32_t bit : { 7u, 0u, 19u, 31u })
        {
            request = rule(kArcherMask | (1u << bit));
            REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        }
        request = rule(kSupportedUnitMask);
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        REQUIRE(normalized.unitMask == kSupportedUnitMask);
    }

    SECTION("publication enables the behavior and an identical replay is idempotent")
    {
        REQUIRE(publish(rule()) == 0);
        REQUIRE(IsEnabled());
        REQUIRE(EffectiveUnitMask() == kArcherMask);
        REQUIRE(publish(rule()) == 0);
        REQUIRE(RuleCount() == 1);
        REQUIRE(publish(rule(kArcherMask, "test.shore", "shore-attack-2")) == 0);
        REQUIRE(publish(rule(kArcherMask, "other.shore", "shore-attack")) == 0);
        REQUIRE(RuleCount() == 3);
    }

    SECTION("a changed request under the same provider and rule ID is a conflict")
    {
        REQUIRE(publish(rule()) == 0);
        REQUIRE(publish(rule(kCatapultBit)) == kConflict);
        REQUIRE(RuleCount() == 1);
        REQUIRE(EffectiveUnitMask() == kArcherMask);
    }

    SECTION("the effective set is the union of every published mask")
    {
        REQUIRE(publish(rule(kArcherMask, "test.shore", "first")) == 0);
        REQUIRE(publish(rule(kCatapultBit | kArcherMask, "other.shore", "second")) == 0);
        REQUIRE(EffectiveUnitMask() == (kArcherMask | kCatapultBit));
        REQUIRE(UnitSelected(EffectiveUnitMask(), kArcher));
        REQUIRE(UnitSelected(EffectiveUnitMask(), kCatapult));
        REQUIRE_FALSE(UnitSelected(EffectiveUnitMask(), kWarrior));
        REQUIRE_FALSE(UnitSelected(EffectiveUnitMask(), -1));
        REQUIRE_FALSE(UnitSelected(0xFFFFFFFF, 32));
        REQUIRE_FALSE(UnitSelected(0xFFFFFFFF, 255));
    }

    SECTION("a replacement removes only its own records and recomputes the set")
    {
        REQUIRE(publish(rule(kArcherMask, "native.shore", "shore-attack")) == 0);
        const Rule owned    = rule(kCatapultBit, "lua.shore", "shore-attack");
        const Rule retained = rule(kArcherMask, "native.shore", "shore-attack");
        size_t     offset   = 0;
        REQUIRE(replace(std::span(&owned, 1), {}, true, offset) == 0);
        REQUIRE(EffectiveUnitMask() == (kArcherMask | kCatapultBit));
        REQUIRE(replace({}, std::span(&owned, 1), true, offset) == 0);
        REQUIRE(EffectiveUnitMask() == kArcherMask);
        REQUIRE(replace({}, std::span(&retained, 1), true, offset) == 0);
        REQUIRE(RuleCount() == 0);
        REQUIRE_FALSE(IsEnabled());
    }

    SECTION("an exclusive replacement refuses an identity it does not own")
    {
        REQUIRE(publish(rule()) == 0);
        const Rule request = rule();
        size_t     offset  = 7;
        REQUIRE(replace(std::span(&request, 1), {}, true, offset) == kConflict);
        REQUIRE(offset == 0);
        REQUIRE(RuleCount() == 1);
    }

    SECTION("a preparation failure leaves the registry unchanged")
    {
        REQUIRE(publish(rule()) == 0);
        static int steps;
        steps                    = 1;
        const Rule        second = rule(kCatapultBit, "test.shore", "shore-attack-2");
        std::vector<Rule> candidate;
        size_t            offset = 0;
        bool              thrown = false;
        {
            auto lock = AcquirePublicationLock();
            try
            {
                BuildCandidate(std::span(&second, 1), candidate, offset, []
                               {
                                   if (steps-- == 0)
                                   {
                                       throw std::bad_alloc();
                                   }
                               });
            }
            catch (const std::bad_alloc&)
            {
                thrown = true;
            }
        }
        REQUIRE(thrown);
        REQUIRE(RuleCount() == 1);
        REQUIRE(EffectiveUnitMask() == kArcherMask);
    }
}

TEST_CASE("shore_ship_attack_gate", "[ctest][shore-ship-attack-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    auto                                       memory = world();

    SECTION("the rule off leaves the native result and reads nothing")
    {
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        REQUIRE(memory.reads == 0);
    }

    REQUIRE(publish(rule()) == 0);

    SECTION("a selected land unit on land aimed at an adjacent enemy ship is admitted")
    {
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("a nonzero native result passes through unread")
    {
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 1) == 1);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 4) == 4);
        REQUIRE(memory.reads == 0);
    }

    SECTION("a unit type outside the effective mask is not admitted")
    {
        memory.unit(1, 3, 1, kWarrior, 0, 6, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
    }

    SECTION("the union of several rules admits every unit it selects")
    {
        memory.unit(1, 3, 1, kCatapult, 0, 6, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        REQUIRE(publish(rule(kCatapultBit, "other.shore", "catapult")) == 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
        memory.unit(1, 3, 1, kArcher, 0, 6, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("an actor whose definition is a ship or an aircraft is not admitted")
    {
        for (const uint32_t flags : { 0x40102u, 0x40104u, 0x40106u })
        {
            memory.definition(kArcher, flags);
            REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        }
    }

    SECTION("only the eight tiles around the actor are admitted, x wrapping at the map width")
    {
        memory.unit(2, 9, 2, kGalleon, 0, 8, 5);
        memory.tile(8, 5, 0x0000, 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 8, 5, 0) == 0);
        memory.unit(1, 3, 1, kArcher, 0, 0, 5);
        memory.tile(0, 5, 0x0000, 2);
        memory.unit(2, 9, 2, kGalleon, 0, 19, 6);
        memory.tile(19, 6, 0x0000, 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 19, 6, 0) == 1);
        memory.unit(2, 9, 2, kGalleon, 0, 18, 5);
        memory.tile(18, 5, 0x0000, 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 18, 5, 0) == 0);
    }

    SECTION("an actor carried aboard its own ship at sea is admitted")
    {
        memory.tile(6, 5, 0x0000, 0);
        memory.unit(1, 4, 1, kGalleon, 0, 6, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("an actor record that is dead, foreign or invalid is not admitted")
    {
        memory.unit(1, 3, 1, kArcher, 0x80000000, 6, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.unit(1, 3, 2, kArcher, 0, 6, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.unit(1, 3, 1, 38, 0, 6, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.unit(1, 3, 0xFF, 0xFF, 0, 6, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
    }

    SECTION("an unusable unit offset keeps the native result")
    {
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset + 1, 7, 5, 0) == 0);
        REQUIRE(shore_ship_attack::GateResult(memory, 0x54 * 256 * 8, 7, 5, 0) == 0);
        REQUIRE(shore_ship_attack::GateResult(memory, UINT32_MAX, 7, 5, 0) == 0);
    }

    SECTION("a target on land is not admitted")
    {
        memory.unit(2, 10, 2, kWarrior, 0, 5, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 5, 5, 0) == 0);
    }

    SECTION("a city or blocked target tile is not admitted")
    {
        for (const uint16_t flags : { uint16_t{ 0x0001 }, uint16_t{ 0x8000 }, uint16_t{ 0x8001 } })
        {
            memory.tile(7, 5, flags, 0);
            REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        }
        memory.tile(7, 5, 0x0004, 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("targets outside the map keep the native result")
    {
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, -1, 5, 0) == 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, -1, 0) == 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 20, 5, 0) == 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 16, 0) == 0);
    }

    SECTION("an enemy ship on the first or last row keeps the native result")
    {
        for (const int32_t y : { 0, 15 })
        {
            memory.unit(1, 3, 1, kArcher, 0, 6, y);
            memory.unit(2, 9, 2, kGalleon, 0, 7, y);
            memory.tile(6, y, 0x0000, 2);
            memory.tile(7, y, 0x0000, 0);
            REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, y, 0) == 0);
        }
        memory.unit(1, 3, 1, kArcher, 0, 6, 14);
        memory.unit(2, 9, 2, kGalleon, 0, 7, 14);
        memory.tile(6, 14, 0x0000, 2);
        memory.tile(7, 14, 0x0000, 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 14, 0) == 1);
    }

    SECTION("an empty sea tile is not admitted")
    {
        memory.unit(2, 9, 0xFF, 0xFF, 0x80000000, -1, -1);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
    }

    SECTION("an occupant that is dead, elsewhere or not a ship does not count")
    {
        memory.unit(2, 9, 2, kGalleon, 0x80000000, 7, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.unit(2, 9, 2, kGalleon, 0, 7, 6);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.unit(2, 9, 2, kWarrior, 0, 7, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
    }

    SECTION("a ship with a passenger of the same player is admitted")
    {
        memory.unit(2, 10, 2, kWarrior, 0, 7, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
        memory.unit(2, 255, 2, kWarrior, 0, 7, 5);
        memory.unit(2, 9, 0xFF, 0xFF, 0x80000000, -1, -1);
        memory.unit(2, 11, 2, 22, 0, 7, 5);
        memory.definition(22, 0x1A);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("a tile shared by two players keeps the native result")
    {
        memory.unit(3, 200, 3, kGalleon, 0, 7, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.unit(3, 200, 3, kWarrior, 0, 7, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
    }

    SECTION("a dead or distant unit of another player does not block the gate")
    {
        memory.unit(3, 200, 3, kGalleon, 0x80000000, 7, 5);
        memory.unit(0, 5, 0, kGalleon, 0, 8, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("a ship of the acting player is not a target")
    {
        memory.unit(2, 9, 0xFF, 0xFF, 0x80000000, -1, -1);
        memory.unit(1, 9, 1, kGalleon, 0, 7, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
    }

    SECTION("a record the native lookup counts under another owner or block keeps the native result")
    {
        memory.unit(2, 10, 3, kWarrior, 0, 7, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.unit(2, 10, 2, 38, 0, 7, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.unit(2, 10, 0xFF, 0xFF, 0x80000000, -1, -1);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("a failed read of any scanned record keeps the native result")
    {
        for (const auto [player, slot] : { std::pair{ 0u, 0u }, std::pair{ 0u, 255u }, std::pair{ 2u, 9u }, std::pair{ 2u, 255u }, std::pair{ 3u, 255u } })
        {
            auto sparse = world();
            sparse.bytes.erase(Memory::unitAddress(player, slot) + 0x1F);
            REQUIRE(shore_ship_attack::GateResult(sparse, kActorOffset, 7, 5, 0) == 0);
        }
    }

    SECTION("a missing definition, terrain or tile flag word keeps the native result")
    {
        for (const uint32_t address : { 0x82F700D8u + 148 * kGalleon + 0x50, 0x82F700D8u + 148 * kArcher + 0x50, 0x8312B288u + 40 * 7 + 5, 0x8312A608u + 2 * (40 * 7 + 5), 0x82F77364u, 0x82F77448u })
        {
            auto sparse = world();
            sparse.bytes.erase(address);
            REQUIRE(shore_ship_attack::GateResult(sparse, kActorOffset, 7, 5, 0) == 0);
        }
    }

    SECTION("a player count outside one to eight, or missing, keeps the native result")
    {
        for (const uint32_t count : { 0u, 9u, 0xFFFFFFFFu })
        {
            memory.word(kPlayerCountWord, count);
            REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        }
        memory.bytes.erase(kPlayerCountWord);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
    }

    SECTION("an inactive acting player or ship owner keeps the native result")
    {
        memory.word(kPlayerCountWord, 1);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.word(kPlayerCountWord, 2);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 0);
        memory.word(kPlayerCountWord, 3);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("a stale record in an inactive block is not scanned")
    {
        memory.word(kPlayerCountWord, 3);
        memory.unit(3, 0, 3, kGalleon, 0, 7, 5);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("a gate that the Move refusal cannot follow stays native")
    {
        const uint32_t address = Memory::unitAddress(1, 3);
        for (const uint32_t target : { address + 2, address + 0xC, address + 0x22, kSelectedWord, kCacheBase + 4 })
        {
            auto locked = world();
            locked.readOnly.insert(target);
            REQUIRE(shore_ship_attack::GateResult(locked, kActorOffset, 7, 5, 0) == 0);
        }
        auto absent = world();
        absent.bytes.erase(kCurrentPlayerWord);
        REQUIRE(shore_ship_attack::GateResult(absent, kActorOffset, 7, 5, 0) == 0);
    }
}

TEST_CASE("shore_ship_attack_target_check", "[ctest][shore-ship-attack-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    auto                                       memory    = world();
    constexpr uint32_t                         kGalleon2 = 0x54 * (256 * 2 + 9);

    SECTION("the rule off keeps the native refusal and reads nothing")
    {
        REQUIRE_FALSE(AllowsShipTarget(memory, kActorOffset, kGalleon2));
        REQUIRE(memory.reads == 0);
    }

    REQUIRE(publish(rule()) == 0);

    SECTION("a selected land unit on land may target an enemy ship at sea")
    {
        REQUIRE(AllowsShipTarget(memory, kActorOffset, kGalleon2));
    }

    SECTION("an attacker aboard a ship at sea may target an enemy ship")
    {
        memory.tile(6, 5, 0x0000, 0);
        REQUIRE(AllowsShipTarget(memory, kActorOffset, kGalleon2));
    }

    SECTION("a unit type outside the effective mask is refused")
    {
        memory.unit(1, 3, 1, kCatapult, 0, 6, 5);
        REQUIRE_FALSE(AllowsShipTarget(memory, kActorOffset, kGalleon2));
    }

    SECTION("a defender that is not a ship, or not at sea, is refused")
    {
        memory.unit(2, 9, 2, kWarrior, 0, 7, 5);
        REQUIRE_FALSE(AllowsShipTarget(memory, kActorOffset, kGalleon2));
        memory.unit(2, 9, 2, kGalleon, 0, 7, 5);
        memory.tile(7, 5, 0x0000, 2);
        REQUIRE_FALSE(AllowsShipTarget(memory, kActorOffset, kGalleon2));
    }

    SECTION("a ship of the attacking player, or an unknown attacker, is refused")
    {
        memory.unit(1, 9, 1, kGalleon, 0, 7, 5);
        REQUIRE_FALSE(AllowsShipTarget(memory, kActorOffset, 0x54 * (256 * 1 + 9)));
        REQUIRE_FALSE(AllowsShipTarget(memory, UINT32_MAX, kGalleon2));
    }
}

TEST_CASE("shore_ship_attack_halving", "[ctest][shore-ship-attack-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    auto                                       memory = world();
    const auto                                 battle = [&](int32_t attackerPlayer, int32_t attackerSlot, int32_t defenderPlayer, int32_t defenderSlot)
    {
        memory.word(kFrame + 1572, static_cast<uint32_t>(attackerPlayer));
        memory.word(kFrame + 1580, static_cast<uint32_t>(attackerSlot));
        memory.word(kFrame + 1596, static_cast<uint32_t>(defenderPlayer));
        memory.word(kFrame + 1604, static_cast<uint32_t>(defenderSlot));
    };
    battle(1, 3, 2, 9);

    SECTION("the rule off keeps the native strength and reads nothing")
    {
        REQUIRE_FALSE(FrameHalvesAttacker(memory, kFrame));
        REQUIRE(memory.reads == 0);
    }

    REQUIRE(publish(rule()) == 0);

    SECTION("a selected land unit attacking an enemy ship at sea is halved, on land or aboard")
    {
        REQUIRE(FrameHalvesAttacker(memory, kFrame));
        memory.tile(6, 5, 0x0000, 0);
        REQUIRE(FrameHalvesAttacker(memory, kFrame));
    }

    SECTION("the weighted attack halves toward zero, so a core of 1 keeps strength")
    {
        REQUIRE(HalveWeightedAttack(100) == 50);
        REQUIRE(HalveWeightedAttack(150) == 75);
        REQUIRE(HalveWeightedAttack(1) == 0);
        REQUIRE(HalveWeightedAttack(-3) == -1);
    }

    SECTION("the combat text line is appended whole, leaving the native reserve")
    {
        const auto text = [&](const std::string& value)
        {
            for (uint32_t i = 0; i < 256; ++i)
            {
                memory.bytes[kFrame + 336 + i] = i < value.size() ? static_cast<uint8_t>(value[i]) : 0;
            }
        };
        const auto read = [&]
        {
            std::string value;
            for (uint32_t i = 0; memory.bytes[kFrame + 336 + i] != 0; ++i)
            {
                value += static_cast<char>(memory.bytes[kFrame + 336 + i]);
            }
            return value;
        };
        text("Veteran +50%\n");
        REQUIRE(AppendHalvingLine(memory, kFrame));
        REQUIRE(read() == "Veteran +50%\nShip Attack -50%\n");
        const std::string full(160 - 18, 'x');
        text(full);
        REQUIRE(AppendHalvingLine(memory, kFrame));
        text(full + "x");
        REQUIRE_FALSE(AppendHalvingLine(memory, kFrame));
        REQUIRE(read() == full + "x");
        text(std::string(255, 'x'));
        memory.bytes[kFrame + 336 + 255] = 'x';
        REQUIRE_FALSE(AppendHalvingLine(memory, kFrame));
        REQUIRE_FALSE(AppendHalvingLine(memory, UINT32_MAX - 300));
    }

    SECTION("a passenger chosen to defend at sea is halved against too")
    {
        memory.unit(2, 10, 2, kWarrior, 0, 7, 5);
        battle(1, 3, 2, 10);
        REQUIRE(FrameHalvesAttacker(memory, kFrame));
    }

    SECTION("an unselected type, a ship attacker or a land defender keeps the native strength")
    {
        memory.unit(2, 10, 2, kWarrior, 0, 5, 5);
        battle(1, 3, 2, 10);
        REQUIRE_FALSE(FrameHalvesAttacker(memory, kFrame));
        battle(1, 3, 2, 9);
        memory.unit(1, 3, 1, kCatapult, 0, 6, 5);
        REQUIRE_FALSE(FrameHalvesAttacker(memory, kFrame));
        battle(2, 9, 1, 3);
        REQUIRE_FALSE(FrameHalvesAttacker(memory, kFrame));
    }

    SECTION("an unusable frame or battle word keeps the native strength")
    {
        REQUIRE_FALSE(FrameHalvesAttacker(memory, 0x1000));
        REQUIRE_FALSE(FrameHalvesAttacker(memory, UINT32_MAX - 0x100));
        battle(1, -1, 2, 9);
        REQUIRE_FALSE(FrameHalvesAttacker(memory, kFrame));
        battle(1, 3, 8, 9);
        REQUIRE_FALSE(FrameHalvesAttacker(memory, kFrame));
        memory.bytes.erase(kFrame + 1604);
        REQUIRE_FALSE(FrameHalvesAttacker(memory, kFrame));
    }
}

TEST_CASE("shore_ship_attack_advance_guard", "[ctest][shore-ship-attack-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    auto                                       memory = world();
    attackFrame(memory, 7, 5);

    SECTION("the rule off leaves the advance native and reads nothing")
    {
        REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset));
        REQUIRE(memory.reads == 0);
    }

    REQUIRE(publish(rule()) == 0);

    SECTION("a land attacker aimed at a sea tile never advances")
    {
        REQUIRE(SkipAdvance(memory, kFrame, kActorOffset));
    }

    SECTION("the guard follows the target tile and not the unit mask")
    {
        memory.unit(1, 3, 1, kWarrior, 0, 6, 5);
        REQUIRE(SkipAdvance(memory, kFrame, kActorOffset));
    }

    SECTION("a target on land keeps the native advance")
    {
        attackFrame(memory, 5, 5);
        REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset));
    }

    SECTION("a ship or aircraft attacker keeps the native advance")
    {
        for (const uint32_t flags : { 0x40102u, 0x40104u, 0x40106u })
        {
            memory.definition(kArcher, flags);
            REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset));
        }
    }

    SECTION("a tile index outside the map keeps the native advance")
    {
        for (const uint32_t index : { 40u * 20, 40u * 7 + 16, 0xFFFFFFFFu })
        {
            memory.word(kFrame + 220, index);
            REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset));
        }
    }

    SECTION("a frame whose flag plane word differs is not the resolver frame")
    {
        memory.word(kFrame + 156, 0x8312A60A);
        REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset));
        memory.bytes.erase(kFrame + 156);
        REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset));
    }

    SECTION("an unusable frame address or attacker offset keeps the native advance")
    {
        REQUIRE_FALSE(SkipAdvance(memory, 0x8000, kActorOffset));
        REQUIRE_FALSE(SkipAdvance(memory, 0xFFFFFFF0, kActorOffset));
        REQUIRE_FALSE(SkipAdvance(memory, kFrame + 0x1000, kActorOffset));
        REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset + 1));
        REQUIRE_FALSE(SkipAdvance(memory, kFrame, 0x54 * 256 * 8));
    }

    SECTION("an attacker record that is missing or foreign keeps the native advance")
    {
        memory.unit(1, 3, 2, kArcher, 0, 6, 5);
        REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset));
        memory.bytes.erase(0x82F700D8 + 148 * kArcher + 0x50);
        memory.unit(1, 3, 1, kArcher, 0, 6, 5);
        REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset));
    }

    SECTION("a missing terrain byte keeps the native advance")
    {
        memory.bytes.erase(0x8312B288 + 40 * 7 + 5);
        REQUIRE_FALSE(SkipAdvance(memory, kFrame, kActorOffset));
    }
}

TEST_CASE("shore_ship_attack_leaves_naval_decisions_unchanged", "[ctest][shore-ship-attack-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;

    // Player 1 slot 4 is a Galleon at (6, 6) beside the enemy city (7, 6) of player 2 held by a Warrior.
    const auto navalWorld = []
    {
        auto memory = world();
        memory.unit(1, 4, 1, kGalleon, 0, 6, 6);
        memory.unit(2, 12, 2, kWarrior, 0, 7, 6);
        memory.tile(6, 6, 0x0000, 0);
        memory.tile(7, 6, 0x0001, 2);
        // The naval gate reads the tile owner plane.
        memory.bytes[0x830E6850 + 40 * 7 + 6] = 2;
        return memory;
    };
    constexpr uint32_t shipOffset = 0x54 * (256 * 1 + 4);
    naval::Rule        navalRule{};
    navalRule.structSize = sizeof(navalRule);
    std::snprintf(navalRule.providerId, sizeof(navalRule.providerId), "%s", "test.naval");
    std::snprintf(navalRule.ruleId, sizeof(navalRule.ruleId), "%s", "naval-attack");
    naval::Rule              normalized{};
    std::vector<naval::Rule> candidate;
    size_t                   offset = 0;
    REQUIRE(naval::NormalizeRequest(&navalRule, normalized) == 0);
    {
        auto lock = naval::AcquirePublicationLock();
        REQUIRE(naval::BuildCandidate(std::span(&normalized, 1), candidate, offset) == 0);
        naval::CommitCandidate(candidate);
    }

    // Each probe: the naval result for a ship at a city, a land unit at a sea tile, and a ship at a sea tile.
    const auto probes = [&](Memory& memory)
    {
        return std::vector<int32_t>{
            naval::GateResult(memory, shipOffset, 7, 6, 0),
            naval::GateResult(memory, kActorOffset, 7, 5, 0),
            naval::GateResult(memory, shipOffset, 7, 5, 0),
        };
    };
    auto       memory  = navalWorld();
    const auto without = probes(memory);
    REQUIRE(without == std::vector<int32_t>{ 1, 0, 0 });
    REQUIRE(publish(rule()) == 0);
    REQUIRE(probes(memory) == without);

    SECTION("the shore decision does not admit a ship at a city or a sea tile")
    {
        REQUIRE(shore_ship_attack::GateResult(memory, shipOffset, 7, 6, 0) == 0);
        REQUIRE(shore_ship_attack::GateResult(memory, shipOffset, 7, 5, 0) == 0);
        REQUIRE(shore_ship_attack::GateResult(memory, kActorOffset, 7, 5, 0) == 1);
    }

    SECTION("the naval move refusal marker is unchanged by a shore rule")
    {
        naval::ClearGateForced();
        naval::NoteGateForced(kActorOffset);
        memory.word(Memory::unitAddress(1, 3) + 0xC, 0x00008000);
        REQUIRE(naval::RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE_FALSE(naval::RefuseForcedMove(memory, 17, 1, 3));
    }
}
