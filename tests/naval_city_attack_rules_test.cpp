#include "naval_city_attack_rules.h"
#include "registry_scope.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

using namespace rerevved::naval_city_attack;

namespace
{

Rule rule(const char* provider = "test.naval", const char* id = "naval-attack")
{
    Rule result{};
    result.structSize = sizeof(result);
    std::snprintf(result.providerId, sizeof(result.providerId), "%s", provider);
    std::snprintf(result.ruleId, sizeof(result.ruleId), "%s", id);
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

GateInput readyGate()
{
    return { true, 0, 0x1A, 0x0001, 2, 1, 3, Occupancy::TileOwner };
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

    void tile(int32_t x, int32_t y, uint16_t flags, uint8_t owner)
    {
        const uint32_t index = 40 * static_cast<uint32_t>(x) + static_cast<uint32_t>(y);
        half(0x8312A608 + 2 * index, flags);
        bytes[0x830E6850 + index] = owner;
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

    uint32_t wordAt(uint32_t address) const
    {
        uint32_t value = 0;
        for (uint32_t i = 0; i < 4; ++i)
        {
            value = (value << 8) | bytes.at(address + i);
        }
        return value;
    }

    uint16_t halfAt(uint32_t address) const
    {
        return static_cast<uint16_t>((bytes.at(address) << 8) | bytes.at(address + 1));
    }
};

constexpr uint32_t kShipOffset = 0x54 * (256 * 1 + 3);

constexpr uint32_t kPlayerCountWord   = 0x82F700AC;
constexpr uint32_t kCurrentPlayerWord = 0x8312B8E8;
constexpr uint32_t kSelectedWord      = 0x8312B8EC;
constexpr uint32_t kCacheBase         = 0x830E33A8;

// Four active players. Player 1 slot 3 is a Galleon (type 21). Player 2 holds a city
// at (7, 5) defended by a Warrior (type 6) in slot 9. A coastal land tile is (8, 5).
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
    memory.definition(21, 0x1A);
    memory.definition(6, 0x40120);
    memory.definition(28, 0x90040);
    memory.unit(1, 3, 1, 21, 0, 6, 5);
    memory.unit(2, 9, 2, 6, 0, 7, 5);
    memory.tile(7, 5, 0x0001, 2);
    memory.tile(8, 5, 0x0000, 2);
    return memory;
}

} // namespace

TEST_CASE("naval_city_attack_rules", "[ctest][naval-city-attack-rules][local-fast]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    REQUIRE_FALSE(IsEnabled());
    REQUIRE(RuleCount() == 0);

    SECTION("a request is validated and its tails are normalized")
    {
        Rule normalized{};
        REQUIRE(NormalizeRequest(nullptr, normalized) == kInvalidArgument);
        auto request       = rule();
        request.structSize = sizeof(Rule) - 1;
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule("", "naval-attack")), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule("test.naval", "Naval")), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule("-naval", "naval-attack")), normalized) == kInvalidArgument);
        request = rule();
        std::memset(request.ruleId, 'a', sizeof(request.ruleId));
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        request             = rule();
        request.reserved[5] = 1;
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);

        request            = rule();
        request.structSize = sizeof(Rule) + 16;
        std::memset(request.providerId + std::strlen(request.providerId) + 1, 'x', 64 - std::strlen(request.providerId) - 1);
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        const auto clean = rule();
        REQUIRE(std::memcmp(&normalized, &clean, sizeof(Rule)) == 0);
    }

    SECTION("publication enables the behavior and an identical replay is idempotent")
    {
        REQUIRE(publish(rule()) == 0);
        REQUIRE(IsEnabled());
        REQUIRE(RuleCount() == 1);
        REQUIRE(publish(rule()) == 0);
        REQUIRE(RuleCount() == 1);
        REQUIRE(publish(rule("test.naval", "naval-attack-2")) == 0);
        REQUIRE(RuleCount() == 2);
        REQUIRE(publish(rule("other.naval", "naval-attack")) == 0);
        REQUIRE(RuleCount() == 3);
    }

    SECTION("a replacement removes only its own records and clears the behavior")
    {
        REQUIRE(publish(rule("native.naval", "naval-attack")) == 0);
        const Rule owned    = rule("lua.naval", "naval-attack");
        const Rule retained = rule("native.naval", "naval-attack");
        size_t     offset   = 0;
        REQUIRE(replace(std::span(&owned, 1), {}, true, offset) == 0);
        REQUIRE(RuleCount() == 2);
        REQUIRE(replace({}, std::span(&owned, 1), true, offset) == 0);
        REQUIRE(RuleCount() == 1);
        REQUIRE(IsEnabled());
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
        const Rule        second = rule("test.naval", "naval-attack-2");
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
    }
}

TEST_CASE("naval_city_attack_gate_decision", "[ctest][naval-city-attack-rules]")
{
    REQUIRE(DecideGate(readyGate()) == 1);

    SECTION("each failed condition keeps the native result")
    {
        auto input    = readyGate();
        input.enabled = false;
        REQUIRE(DecideGate(input) == 0);

        input              = readyGate();
        input.nativeResult = 1;
        REQUIRE(DecideGate(input) == 1);
        input.nativeResult = 5;
        REQUIRE(DecideGate(input) == 5);

        for (const uint32_t flags : { 0x0u, 0x4u, 0x40120u, 0x10001u })
        {
            input            = readyGate();
            input.actorFlags = flags;
            REQUIRE(DecideGate(input) == 0);
        }

        for (const uint16_t flags : { uint16_t{ 0x0000 }, uint16_t{ 0x0004 }, uint16_t{ 0x8000 }, uint16_t{ 0x8001 } })
        {
            input           = readyGate();
            input.tileFlags = flags;
            REQUIRE(DecideGate(input) == 0);
        }

        input           = readyGate();
        input.tileOwner = input.actingPlayer;
        REQUIRE(DecideGate(input) == 0);
        for (const int32_t owner : { -1, 8, 255 })
        {
            input           = readyGate();
            input.tileOwner = owner;
            REQUIRE(DecideGate(input) == 0);
        }

        for (const auto occupancy : { Occupancy::None, Occupancy::Mixed })
        {
            input           = readyGate();
            input.occupancy = occupancy;
            REQUIRE(DecideGate(input) == 0);
        }
    }

    SECTION("both players must be below the native player count")
    {
        auto input        = readyGate();
        input.playerCount = 2;
        REQUIRE(DecideGate(input) == 0);
        input.playerCount = 3;
        REQUIRE(DecideGate(input) == 1);
        input.actingPlayer = 3;
        input.playerCount  = 3;
        REQUIRE(DecideGate(input) == 0);
        for (const int32_t count : { -1, 0, 9 })
        {
            input             = readyGate();
            input.playerCount = count;
            REQUIRE(DecideGate(input) == 0);
        }
        input              = readyGate();
        input.actingPlayer = -1;
        REQUIRE(DecideGate(input) == 0);
    }

    SECTION("the candidate test ignores only the occupant")
    {
        auto input      = readyGate();
        input.occupancy = Occupancy::None;
        REQUIRE(GateCandidate(input));
        input.tileFlags = 0;
        REQUIRE_FALSE(GateCandidate(input));
    }

    SECTION("a mixed or empty tile is classified from every scanned record")
    {
        OccupancyScan scan;
        REQUIRE(Classify(scan) == Occupancy::None);
        Observe(scan, 2, { 2, 6, 0, 7, 4 }, 2, 7, 5);
        Observe(scan, 0, { -1, -1, 0x80000000, 7, 5 }, 2, 7, 5);
        Observe(scan, 1, { 1, 6, 0x80000000, 7, 5 }, 2, 7, 5);
        REQUIRE(Classify(scan) == Occupancy::None);
        Observe(scan, 2, { 2, 6, 0, 7, 5 }, 2, 7, 5);
        REQUIRE(Classify(scan) == Occupancy::TileOwner);
        Observe(scan, 2, { 2, 7, 0, 7, 5 }, 2, 7, 5);
        REQUIRE(Classify(scan) == Occupancy::TileOwner);
        Observe(scan, 1, { 1, 6, 0, 7, 5 }, 2, 7, 5);
        REQUIRE(Classify(scan) == Occupancy::Mixed);
    }

    SECTION("any record the native lookup counts in another block makes the tile mixed")
    {
        OccupancyScan scan;
        Observe(scan, 3, { 3, 6, 0, 7, 5 }, 2, 7, 5);
        REQUIRE(Classify(scan) == Occupancy::Mixed);
        scan = {};
        Observe(scan, 2, { 3, 6, 0, 7, 5 }, 2, 7, 5);
        REQUIRE(Classify(scan) == Occupancy::Mixed);
        scan = {};
        Observe(scan, 2, { 2, 39, 0, 7, 5 }, 2, 7, 5);
        REQUIRE(Classify(scan) == Occupancy::Mixed);
        scan = {};
        Observe(scan, 0, { 0, 6, 0x7FFFFFFF, 7, 5 }, 2, 7, 5);
        REQUIRE(Classify(scan) == Occupancy::Mixed);
    }

    SECTION("the lookup match ignores validity and block but not liveness, bytes or position")
    {
        REQUIRE(IsLookupMatch({ 3, 99, 0, 7, 5 }, 7, 5));
        REQUIRE_FALSE(IsLookupMatch({ -1, 6, 0, 7, 5 }, 7, 5));
        REQUIRE_FALSE(IsLookupMatch({ 2, -1, 0, 7, 5 }, 7, 5));
        REQUIRE_FALSE(IsLookupMatch({ 2, 6, 0x80000000, 7, 5 }, 7, 5));
        REQUIRE_FALSE(IsLookupMatch({ 2, 6, 0, 8, 5 }, 7, 5));
        REQUIRE_FALSE(IsLookupMatch({ 2, 6, 0, 7, 4 }, 7, 5));
    }

    SECTION("a live occupant matches owner, validity, state and coordinates")
    {
        const UnitRecord unit{ 2, 6, 0x00000000, 7, 5 };
        REQUIRE(IsLiveOccupant(unit, 2, 7, 5));
        REQUIRE(IsLiveOccupant({ 2, 37, 0x7FFFFFFF, 7, 5 }, 2, 7, 5));
        REQUIRE(IsLiveOccupant({ 2, 38, 0, 7, 5 }, 2, 7, 5));
        REQUIRE_FALSE(IsLiveOccupant({ 3, 6, 0, 7, 5 }, 2, 7, 5));
        REQUIRE_FALSE(IsLiveOccupant({ -1, 6, 0, 7, 5 }, -1, 7, 5));
        REQUIRE_FALSE(IsLiveOccupant({ 2, 39, 0, 7, 5 }, 2, 7, 5));
        REQUIRE_FALSE(IsLiveOccupant({ 2, -1, 0, 7, 5 }, 2, 7, 5));
        REQUIRE_FALSE(IsLiveOccupant({ 2, 6, 0x80000000, 7, 5 }, 2, 7, 5));
        REQUIRE_FALSE(IsLiveOccupant({ 2, 6, 0, 8, 5 }, 2, 7, 5));
        REQUIRE_FALSE(IsLiveOccupant({ 2, 6, 0, 7, 4 }, 2, 7, 5));
        REQUIRE_FALSE(IsLiveOccupant({ 8, 6, 0, 7, 5 }, 8, 7, 5));
    }
}

TEST_CASE("naval_city_attack_strength", "[ctest][naval-city-attack-rules]")
{
    REQUIRE(StrengthApplies(true, 0x1A, 0x0001));
    REQUIRE(StrengthApplies(true, 0x02, 0x8001));
    REQUIRE_FALSE(StrengthApplies(false, 0x1A, 0x0001));
    REQUIRE_FALSE(StrengthApplies(true, 0x0C, 0x0001));
    REQUIRE_FALSE(StrengthApplies(true, 0x40120, 0x0001));
    REQUIRE_FALSE(StrengthApplies(true, 0x1A, 0x0000));
    REQUIRE_FALSE(StrengthApplies(true, 0x1A, 0x0004));

    REQUIRE(AttackerSupport(true, 0) == 0);
    REQUIRE(AttackerSupport(true, 300) == 0);
    REQUIRE(AttackerSupport(true, -100) == 0);
    REQUIRE(AttackerSupport(false, 300) == 300);
    REQUIRE(AttackerSupport(false, 0) == 0);
}

TEST_CASE("naval_city_attack_guest_gate", "[ctest][naval-city-attack-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    auto                                       memory = world();

    SECTION("the rule off leaves the native result and reads nothing")
    {
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
        REQUIRE(memory.reads == 0);
    }

    REQUIRE(publish(rule()) == 0);

    SECTION("a ship aimed at an enemy city with a live defender is admitted")
    {
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 1);
    }

    SECTION("a player and slot name the same unit")
    {
        REQUIRE(UnitOffset(1, 3) == kShipOffset);
        REQUIRE(GateResult(memory, UnitOffset(-1, 3), 7, 5, 0) == 0);
        REQUIRE(GateResult(memory, UnitOffset(1, 256), 7, 5, 0) == 0);
        REQUIRE(GateResult(memory, UnitOffset(8, 0), 7, 5, 0) == 0);
    }

    SECTION("a Galley stays refused")
    {
        memory.unit(1, 3, 1, 20, 0, 6, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("a nonzero native result passes through unread")
    {
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 1) == 1);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 4) == 4);
        REQUIRE(memory.reads == 0);
    }

    SECTION("a non-city land tile stays refused even when an enemy stands on it")
    {
        memory.unit(2, 10, 2, 6, 0, 8, 5);
        REQUIRE(GateResult(memory, kShipOffset, 8, 5, 0) == 0);
    }

    SECTION("a blocked city tile stays refused")
    {
        memory.tile(7, 5, 0x8001, 2);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("an empty enemy city stays refused")
    {
        memory.unit(2, 9, 0xFF, 0xFF, 0x80000000, -1, -1);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("an occupant that is dead, elsewhere or recorded under another owner does not count")
    {
        memory.unit(2, 9, 2, 6, 0x80000000, 7, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
        memory.unit(2, 9, 2, 6, 0, 7, 6);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
        memory.unit(2, 9, 3, 6, 0, 7, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("a unit of the acting player on the city tile keeps the native result")
    {
        memory.unit(1, 5, 1, 6, 0, 7, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("a unit of a third player on the city tile keeps the native result")
    {
        memory.unit(3, 200, 3, 6, 0, 7, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("a dead or distant unit of another player does not block the gate")
    {
        memory.unit(3, 200, 3, 6, 0x80000000, 7, 5);
        memory.unit(1, 5, 1, 6, 0, 8, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 1);
    }

    SECTION("a failed read of any scanned record keeps the native result")
    {
        for (const auto [player, slot] : { std::pair{ 0u, 0u }, std::pair{ 0u, 255u }, std::pair{ 2u, 9u }, std::pair{ 2u, 255u }, std::pair{ 3u, 255u } })
        {
            auto sparse = world();
            sparse.bytes.erase(Memory::unitAddress(player, slot) + 0x1F);
            REQUIRE(GateResult(sparse, kShipOffset, 7, 5, 0) == 0);
        }
    }

    SECTION("a missing player count keeps the native result")
    {
        memory.bytes.erase(kPlayerCountWord);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("a player count outside one to eight keeps the native result")
    {
        for (const uint32_t count : { 0u, 9u, 0xFFFFFFFFu })
        {
            memory.word(kPlayerCountWord, count);
            REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
        }
    }

    SECTION("an inactive city owner or acting player keeps the native result")
    {
        memory.word(kPlayerCountWord, 2);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
        memory.word(kPlayerCountWord, 3);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 1);
        memory.tile(7, 5, 0x0001, 3);
        memory.unit(3, 200, 3, 6, 0, 7, 5);
        memory.unit(2, 9, 0xFF, 0xFF, 0x80000000, -1, -1);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
        memory.word(kPlayerCountWord, 4);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 1);
        memory.word(kPlayerCountWord, 1);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("a stale record in an inactive block is not scanned")
    {
        memory.word(kPlayerCountWord, 3);
        memory.unit(3, 0, 3, 6, 0, 7, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 1);
    }

    SECTION("the last record of the owner is scanned")
    {
        memory.unit(2, 9, 0xFF, 0xFF, 0x80000000, -1, -1);
        memory.unit(2, 255, 2, 28, 0, 7, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 1);
    }

    SECTION("an attack on a city of the acting player is not admitted")
    {
        memory.tile(7, 5, 0x0001, 1);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("a unit that is not a ship is not admitted")
    {
        memory.definition(21, 0x40120);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("an unusable unit record keeps the native result")
    {
        REQUIRE(GateResult(memory, kShipOffset + 1, 7, 5, 0) == 0);
        REQUIRE(GateResult(memory, 0x54 * 256 * 8, 7, 5, 0) == 0);
        memory.unit(1, 3, 2, 21, 0, 6, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
        memory.unit(1, 3, 1, 39, 0, 6, 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }

    SECTION("targets outside the map keep the native result")
    {
        REQUIRE(GateResult(memory, kShipOffset, -1, 5, 0) == 0);
        REQUIRE(GateResult(memory, kShipOffset, 7, -1, 0) == 0);
        REQUIRE(GateResult(memory, kShipOffset, 20, 5, 0) == 0);
        REQUIRE(GateResult(memory, kShipOffset, 7, 16, 0) == 0);
    }

    SECTION("unreadable guest memory keeps the native result")
    {
        memory.bytes.erase(0x830E6850 + 40 * 7 + 5);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 0);
    }
}

TEST_CASE("naval_city_attack_guest_strength", "[ctest][naval-city-attack-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    auto                                       memory   = world();
    constexpr uint32_t                         frame    = 0x40000000;
    const auto                                 setFrame = [&](int32_t attackerPlayer, int32_t attackerSlot, int32_t defenderPlayer, int32_t defenderSlot)
    {
        memory.word(frame + 1572, static_cast<uint32_t>(attackerPlayer));
        memory.word(frame + 1580, static_cast<uint32_t>(attackerSlot));
        memory.word(frame + 1596, static_cast<uint32_t>(defenderPlayer));
        memory.word(frame + 1604, static_cast<uint32_t>(defenderSlot));
    };
    setFrame(1, 3, 2, 9);

    SECTION("the rule off keeps native strength and reads nothing")
    {
        REQUIRE_FALSE(FrameStrengthApplies(memory, frame));
        REQUIRE(memory.reads == 0);
    }

    REQUIRE(publish(rule()) == 0);

    SECTION("a ship attacking a unit on a city tile applies")
    {
        REQUIRE(FrameStrengthApplies(memory, frame));
    }

    SECTION("a defender outside a city keeps native strength")
    {
        memory.unit(2, 9, 2, 6, 0, 8, 5);
        REQUIRE_FALSE(FrameStrengthApplies(memory, frame));
    }

    SECTION("a blocked city tile still counts as a city for strength")
    {
        memory.tile(7, 5, 0x8001, 2);
        REQUIRE(FrameStrengthApplies(memory, frame));
    }

    SECTION("an attacker that is not a ship keeps native strength")
    {
        memory.definition(21, 0x40120);
        REQUIRE_FALSE(FrameStrengthApplies(memory, frame));
    }

    SECTION("an attacker record that does not match its frame words is ignored")
    {
        memory.unit(1, 3, 2, 21, 0, 6, 5);
        REQUIRE_FALSE(FrameStrengthApplies(memory, frame));
    }

    SECTION("a missing or mismatched defender is ignored")
    {
        setFrame(1, 3, 2, -1);
        REQUIRE_FALSE(FrameStrengthApplies(memory, frame));
        setFrame(1, 3, -1, -1);
        REQUIRE_FALSE(FrameStrengthApplies(memory, frame));
        setFrame(1, 3, 3, 9);
        REQUIRE_FALSE(FrameStrengthApplies(memory, frame));
    }

    SECTION("an unusable frame address is ignored")
    {
        REQUIRE_FALSE(FrameStrengthApplies(memory, 0x8000));
        REQUIRE_FALSE(FrameStrengthApplies(memory, 0xFFFFFFF0));
        REQUIRE_FALSE(FrameStrengthApplies(memory, frame + 0x1000));
    }
}

namespace
{

Memory producerState(uint32_t flagWord = 0x00008000)
{
    auto memory = world();
    memory.unit(1, 3, 1, 21, flagWord, 6, 5);
    const uint32_t address    = Memory::unitAddress(1, 3);
    memory.bytes[address + 2] = 5;
    memory.half(address + 0x22, 0x1234);
    return memory;
}

} // namespace

TEST_CASE("naval_city_attack_move_guard", "[ctest][naval-city-attack-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    ClearGateForced();
    const uint32_t address = Memory::unitAddress(1, 3);

    SECTION("a forced ship move is refused and its producer state is released")
    {
        auto memory = producerState();
        REQUIRE(publish(rule()) == 0);
        NoteGateForced(kShipOffset);
        REQUIRE(RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE(memory.wordAt(address + 0xC) == 0x00000000);
        REQUIRE(memory.bytes.at(address + 2) == 0);
        REQUIRE(memory.halfAt(address + 0x22) == 0xFFFF);
        REQUIRE(memory.wordAt(kSelectedWord) == 0xFFFFFFFF);
        REQUIRE(memory.wordAt(kCacheBase + 4) == 0xFFFFFFFF);
        REQUIRE(memory.wordAt(kCurrentPlayerWord) == 1);
        REQUIRE(memory.wordAt(kCacheBase + 8) == 0xFFFFFFFF);
    }

    SECTION("the refusal is consumed by the pass that took it")
    {
        auto memory = producerState();
        REQUIRE(publish(rule()) == 0);
        NoteGateForced(kShipOffset);
        REQUIRE(RefuseForcedMove(memory, 17, 1, 3));
        memory.word(address + 0xC, 0x00008000);
        REQUIRE_FALSE(RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE(memory.wordAt(address + 0xC) == 0x00008000);
    }

    SECTION("an actor whose flag word has bit 0 keeps its budget, pending command and selection")
    {
        auto memory = producerState(0x00008001);
        REQUIRE(publish(rule()) == 0);
        NoteGateForced(kShipOffset);
        REQUIRE(RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE(memory.wordAt(address + 0xC) == 0x00000001);
        REQUIRE(memory.bytes.at(address + 2) == 5);
        REQUIRE(memory.halfAt(address + 0x22) == 0x1234);
        REQUIRE(memory.wordAt(kSelectedWord) == 3);
        REQUIRE(memory.wordAt(kCacheBase + 4) == 3);
    }

    SECTION("a selection or cache that names another unit is left alone")
    {
        auto memory = producerState();
        memory.word(kSelectedWord, 4);
        memory.word(kCacheBase + 4, 9);
        REQUIRE(publish(rule()) == 0);
        NoteGateForced(kShipOffset);
        REQUIRE(RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE(memory.wordAt(address + 0xC) == 0x00000000);
        REQUIRE(memory.halfAt(address + 0x22) == 0xFFFF);
        REQUIRE(memory.wordAt(kSelectedWord) == 4);
        REQUIRE(memory.wordAt(kCacheBase + 4) == 9);

        memory = producerState();
        memory.word(kCurrentPlayerWord, 2);
        NoteGateForced(kShipOffset);
        REQUIRE(RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE(memory.wordAt(kSelectedWord) == 3);
        REQUIRE(memory.wordAt(kCacheBase + 4) == 0xFFFFFFFF);
    }

    SECTION("a move that the gate did not force is not refused")
    {
        auto memory = producerState();
        REQUIRE(publish(rule()) == 0);
        REQUIRE_FALSE(RefuseForcedMove(memory, 17, 1, 3));
        NoteGateForced(kShipOffset);
        ClearGateForced();
        REQUIRE_FALSE(RefuseForcedMove(memory, 17, 1, 3));
        NoteGateForced(0x54 * (256 * 1 + 4));
        REQUIRE_FALSE(RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE(memory.wordAt(address + 0xC) == 0x00008000);
        REQUIRE(memory.halfAt(address + 0x22) == 0x1234);
    }

    SECTION("only the Move command for a valid unit is refused")
    {
        auto memory = producerState();
        REQUIRE(publish(rule()) == 0);
        for (const auto [command, player, slot] : { std::tuple{ 16u, 1, 3 }, std::tuple{ 17u, 8, 3 }, std::tuple{ 17u, -1, 3 }, std::tuple{ 17u, 1, 256 }, std::tuple{ 17u, 1, -1 }, std::tuple{ 17u, 2, 3 } })
        {
            NoteGateForced(kShipOffset);
            REQUIRE_FALSE(RefuseForcedMove(memory, command, player, slot));
        }
        REQUIRE(memory.wordAt(address + 0xC) == 0x00008000);
    }

    SECTION("no rule and no marker leaves the move native without reading state")
    {
        auto memory = producerState();
        REQUIRE_FALSE(RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE(memory.reads == 0);
        REQUIRE(memory.wordAt(address + 0xC) == 0x00008000);
    }

    SECTION("a rule withdrawn between the gate and the guard still refuses")
    {
        auto memory = producerState();
        REQUIRE(publish(rule()) == 0);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 1);
        NoteGateForced(kShipOffset);
        ResetForTests();
        REQUIRE_FALSE(IsEnabled());
        REQUIRE(RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE(memory.wordAt(address + 0xC) == 0x00000000);
        REQUIRE(memory.halfAt(address + 0x22) == 0xFFFF);
        REQUIRE(memory.wordAt(kSelectedWord) == 0xFFFFFFFF);
    }

    SECTION("a matching marker is never permitted, whatever state the unit has")
    {
        const std::vector<uint32_t> addresses{ address + 0xC, address + 0xE, address + 2, address + 0x22, address + 0x23, kCurrentPlayerWord, kSelectedWord, kCacheBase + 4 };
        for (const bool missing : { true, false })
        {
            for (const uint32_t target : addresses)
            {
                auto memory = producerState();
                if (missing)
                {
                    memory.bytes.erase(target);
                }
                else
                {
                    memory.readOnly.insert(target);
                }
                NoteGateForced(kShipOffset);
                REQUIRE(RefuseForcedMove(memory, 17, 1, 3));
            }
        }
    }

    SECTION("a write that cannot be made is skipped and the rest is released")
    {
        auto memory = producerState();
        memory.readOnly.insert(address + 0x22);
        NoteGateForced(kShipOffset);
        REQUIRE(RefuseForcedMove(memory, 17, 1, 3));
        REQUIRE(memory.wordAt(address + 0xC) == 0x00000000);
        REQUIRE(memory.bytes.at(address + 2) == 0);
        REQUIRE(memory.halfAt(address + 0x22) == 0x1234);
        REQUIRE(memory.wordAt(kSelectedWord) == 0xFFFFFFFF);
        REQUIRE(memory.wordAt(kCacheBase + 4) == 0xFFFFFFFF);
    }

    SECTION("a busy bit that cannot be released leaves budget, pending command and selection")
    {
        for (const bool missing : { true, false })
        {
            for (const uint32_t target : { address + 0xC, address + 0xE })
            {
                if (!missing && target == address + 0xC)
                {
                    continue;
                }
                auto memory = producerState();
                if (missing)
                {
                    memory.bytes.erase(target);
                }
                else
                {
                    memory.readOnly.insert(target);
                }
                NoteGateForced(kShipOffset);
                REQUIRE(RefuseForcedMove(memory, 17, 1, 3));
                REQUIRE(memory.bytes.at(address + 2) == 5);
                REQUIRE(memory.halfAt(address + 0x22) == 0x1234);
                REQUIRE(memory.wordAt(kSelectedWord) == 3);
                REQUIRE(memory.wordAt(kCacheBase + 4) == 3);
            }
        }
    }
}

TEST_CASE("naval_city_attack_gate_preflight", "[ctest][naval-city-attack-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    ClearGateForced();
    const uint32_t address = Memory::unitAddress(1, 3);
    REQUIRE(publish(rule()) == 0);

    SECTION("with every refusal target writable the gate is forced")
    {
        auto memory = world();
        REQUIRE(CanRefuseMove(memory, kShipOffset));
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 1);
    }

    SECTION("an unwritable or missing refusal target keeps the gate native")
    {
        const std::vector<uint32_t> targets{ address + 2, address + 0xC, address + 0xF, address + 0x22, address + 0x23, kSelectedWord, kSelectedWord + 3, kCacheBase + 4, kCacheBase + 7, kCurrentPlayerWord };
        for (const uint32_t target : targets)
        {
            auto locked = world();
            locked.readOnly.insert(target);
            auto absent = world();
            absent.bytes.erase(target);
            for (auto* memory : { &locked, &absent })
            {
                if (target != kCurrentPlayerWord || memory == &absent)
                {
                    REQUIRE_FALSE(CanRefuseMove(*memory, kShipOffset));
                    REQUIRE(GateResult(*memory, kShipOffset, 7, 5, 0) == 0);
                }
            }
        }
    }

    SECTION("a read-only current player word is enough because it is only read")
    {
        auto memory = world();
        memory.readOnly.insert(kCurrentPlayerWord);
        REQUIRE(GateResult(memory, kShipOffset, 7, 5, 0) == 1);
    }

    SECTION("an unusable unit offset cannot be refused")
    {
        auto memory = world();
        REQUIRE_FALSE(CanRefuseMove(memory, kShipOffset + 1));
        REQUIRE_FALSE(CanRefuseMove(memory, 0x54 * 256 * 8));
    }
}
