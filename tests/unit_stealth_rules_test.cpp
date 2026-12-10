#include "registry_scope.hpp"
#include "unit_stealth_rules.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace rerevved::unit_stealth;

namespace
{

constexpr uint32_t kWarrior    = 6;
constexpr uint32_t kArcher     = 9;
constexpr uint32_t kSubmarine  = 19;
constexpr uint32_t kGalley     = 20;
constexpr uint32_t kBattleship = 23;
constexpr uint32_t kSubBit     = 1u << kSubmarine;
constexpr uint32_t kBattleBit  = 1u << kBattleship;
constexpr uint32_t kArcherBit  = 1u << kArcher;

constexpr uint32_t kPlayerCountWord = 0x82F700AC;
constexpr uint32_t kKeepMasks       = 0x830E9060;
constexpr uint32_t kHiddenPlayer    = 2;
constexpr uint32_t kHiddenSlot      = 4;

Rule rule(uint32_t units = kSubBit, uint32_t detectors = 0, int32_t movement = 0, const char* provider = "test.stealth", const char* id = "stealth")
{
    Rule result{};
    result.structSize = sizeof(result);
    std::snprintf(result.providerId, sizeof(result.providerId), "%s", provider);
    std::snprintf(result.ruleId, sizeof(result.ruleId), "%s", id);
    result.unitMask     = units;
    result.detectorMask = detectors;
    result.movement     = movement;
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

    uint16_t half(uint32_t address) const
    {
        return static_cast<uint16_t>((bytes.at(address) << 8) | bytes.at(address + 1));
    }

    static uint32_t unitAddress(uint32_t player, uint32_t slot)
    {
        return 0x830F2BF0 + 0x54 * (256 * player + slot);
    }

    static uint32_t maskAddress(uint32_t player, uint32_t slot)
    {
        return unitAddress(player, slot) + 0x18;
    }

    void unit(uint32_t player, uint32_t slot, uint8_t owner, uint8_t type, uint32_t state, int16_t x, int16_t y, uint16_t mask = 0)
    {
        const uint32_t address = unitAddress(player, slot);
        for (uint32_t i = 0; i < 0x54; ++i)
        {
            bytes[address + i] = 0;
        }
        bytes[address]     = owner;
        bytes[address + 1] = type;
        word(address + 0xC, state);
        half(address + 0x18, mask);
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

    void tile(int32_t x, int32_t y, uint16_t flags, int8_t territory)
    {
        const uint32_t index = 40 * static_cast<uint32_t>(x) + static_cast<uint32_t>(y);
        half(0x8312A608 + 2 * index, flags);
        bytes[0x830E8790 + index] = static_cast<uint8_t>(territory);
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
            if (!bytes.contains(address + i))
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

// Four active players on a 20 by 16 map without cities. Player 2 slot 4 is a Submarine at
// (10, 5) that the native pass left visible to players 0 to 3.
Memory world(uint16_t nativeMask = 0xF)
{
    Memory memory;
    memory.word(kPlayerCountWord, 4);
    memory.word(0x82F77364, 20);
    memory.word(0x82F77448, 16);
    memory.emptyBlocks(4);
    for (int32_t x = 0; x < 20; ++x)
    {
        for (int32_t y = 0; y < 16; ++y)
        {
            memory.tile(x, y, 0, -1);
        }
    }
    for (uint32_t player = 0; player < 8; ++player)
    {
        memory.half(kKeepMasks + 2 * player, static_cast<uint16_t>(1u << player));
    }
    memory.unit(kHiddenPlayer, kHiddenSlot, kHiddenPlayer, kSubmarine, 0, 10, 5, nativeMask);
    return memory;
}

uint16_t hiddenMask(const Memory& memory)
{
    return memory.half(Memory::maskAddress(kHiddenPlayer, kHiddenSlot));
}

bool apply(Memory& memory)
{
    return ApplyVisibilityMask(memory, Memory::maskAddress(kHiddenPlayer, kHiddenSlot));
}

} // namespace

TEST_CASE("unit_stealth_rules", "[ctest][unit-stealth-rules][local-fast]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    REQUIRE_FALSE(IsEnabled());
    REQUIRE(RuleCount() == 0);
    REQUIRE(EffectiveUnitMask() == 0);
    REQUIRE(EffectiveDetectorMask() == 0);

    SECTION("a request is validated and its tails are normalized")
    {
        Rule normalized{};
        REQUIRE(NormalizeRequest(nullptr, normalized) == kInvalidArgument);
        auto request       = rule();
        request.structSize = sizeof(Rule) - 1;
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule(kSubBit, 0, 0, "", "stealth")), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule(kSubBit, 0, 0, "test.stealth", "Stealth")), normalized) == kInvalidArgument);
        request = rule();
        std::memset(request.ruleId, 'a', sizeof(request.ruleId));
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        request             = rule();
        request.reserved[2] = 1;
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);

        request            = rule();
        request.structSize = sizeof(Rule) + 16;
        std::memset(request.providerId + std::strlen(request.providerId) + 1, 'x', 64 - std::strlen(request.providerId) - 1);
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        const auto clean = rule();
        REQUIRE(std::memcmp(&normalized, &clean, sizeof(Rule)) == 0);
    }

    SECTION("the masks and the movement are range checked")
    {
        Rule normalized{};
        auto request = rule(0);
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        // Types 7 (militia), 0, 20 (galley) and 31 are outside the supported set.
        for (const uint32_t bit : { 7u, 0u, kGalley, 31u })
        {
            request = rule(kSubBit | (1u << bit));
            REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
            request = rule(kSubBit, 1u << bit);
            REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        }
        request = rule(kSupportedUnitMask, kSupportedUnitMask, 3);
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        REQUIRE((normalized.unitMask == kSupportedUnitMask && normalized.detectorMask == kSupportedUnitMask && normalized.movement == 3));
        REQUIRE(NormalizeRequest(&(request = rule(kSubBit | kBattleBit, 0, 0)), normalized) == 0);
        REQUIRE(NormalizeRequest(&(request = rule(kSubBit, 0, -1)), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule(kSubBit, 0, 4)), normalized) == kInvalidArgument);
    }

    SECTION("publication enables the behavior and an identical replay is idempotent")
    {
        REQUIRE(publish(rule(kSubBit, kArcherBit, 1)) == 0);
        REQUIRE(IsEnabled());
        REQUIRE(EffectiveUnitMask() == kSubBit);
        REQUIRE(EffectiveDetectorMask() == kArcherBit);
        REQUIRE(publish(rule(kSubBit, kArcherBit, 1)) == 0);
        REQUIRE(RuleCount() == 1);
        REQUIRE(publish(rule(kSubBit, 0, 0, "test.stealth", "stealth-2")) == 0);
        REQUIRE(publish(rule(kSubBit, 0, 0, "other.stealth", "stealth")) == 0);
        REQUIRE(RuleCount() == 3);
    }

    SECTION("a changed request under the same provider and rule ID is a conflict")
    {
        REQUIRE(publish(rule()) == 0);
        REQUIRE(publish(rule(kBattleBit)) == kConflict);
        REQUIRE(publish(rule(kSubBit, kArcherBit)) == kConflict);
        REQUIRE(publish(rule(kSubBit, 0, 2)) == kConflict);
        REQUIRE(RuleCount() == 1);
        REQUIRE(EffectiveUnitMask() == kSubBit);
    }

    SECTION("the effective sets are unions and the movement is the largest listing the type")
    {
        REQUIRE(publish(rule(kSubBit, kArcherBit, 1, "test.stealth", "first")) == 0);
        REQUIRE(publish(rule(kSubBit | kBattleBit, kBattleBit, 3, "other.stealth", "second")) == 0);
        REQUIRE(publish(rule(kBattleBit, 0, 2, "other.stealth", "third")) == 0);
        REQUIRE(EffectiveUnitMask() == (kSubBit | kBattleBit));
        REQUIRE(EffectiveDetectorMask() == (kArcherBit | kBattleBit));
        REQUIRE(UnitSelected(EffectiveUnitMask(), kSubmarine));
        REQUIRE_FALSE(UnitSelected(EffectiveUnitMask(), kWarrior));
        REQUIRE_FALSE(UnitSelected(EffectiveUnitMask(), -1));
        REQUIRE_FALSE(UnitSelected(0xFFFFFFFF, 32));
        REQUIRE(MovementBonus(kSubmarine) == 3);
        REQUIRE(MovementBonus(kBattleship) == 3);
    }

    SECTION("a replacement removes only its own records and recomputes the set")
    {
        REQUIRE(publish(rule(kSubBit, 0, 1, "native.stealth", "stealth")) == 0);
        const Rule owned    = rule(kBattleBit, kSubBit, 2, "lua.stealth", "stealth");
        const Rule retained = rule(kSubBit, 0, 1, "native.stealth", "stealth");
        size_t     offset   = 0;
        REQUIRE(replace(std::span(&owned, 1), {}, true, offset) == 0);
        REQUIRE(EffectiveUnitMask() == (kSubBit | kBattleBit));
        REQUIRE(MovementBonus(kBattleship) == 2);
        REQUIRE(replace({}, std::span(&owned, 1), true, offset) == 0);
        REQUIRE((EffectiveUnitMask() == kSubBit && EffectiveDetectorMask() == 0));
        REQUIRE((MovementBonus(kBattleship) == 0 && MovementBonus(kSubmarine) == 1));
        REQUIRE(replace({}, std::span(&retained, 1), true, offset) == 0);
        REQUIRE(RuleCount() == 0);
        REQUIRE_FALSE(IsEnabled());
        REQUIRE(MovementBonus(kSubmarine) == 0);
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
        const Rule        second = rule(kBattleBit, 0, 1, "test.stealth", "stealth-2");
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
        REQUIRE(EffectiveUnitMask() == kSubBit);
        REQUIRE(MovementBonus(kBattleship) == 0);
    }
}

TEST_CASE("unit_stealth_movement", "[ctest][unit-stealth-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    REQUIRE(MovementBonus(kSubmarine) == 0);
    REQUIRE(publish(rule(kSubBit, 0, 2)) == 0);
    REQUIRE(MovementBonus(kSubmarine) == 2);
    REQUIRE(MovementBonus(kBattleship) == 0);
    REQUIRE(MovementBonus(kWarrior) == 0);
    REQUIRE(MovementBonus(-1) == 0);
    REQUIRE(MovementBonus(32) == 0);
    REQUIRE(publish(rule(kBattleBit, 0, 0, "test.stealth", "zero")) == 0);
    REQUIRE(MovementBonus(kBattleship) == 0);
}

TEST_CASE("unit_stealth_visibility", "[ctest][unit-stealth-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    auto                                       memory = world();

    SECTION("the rule off leaves the mask and reads nothing")
    {
        REQUIRE_FALSE(apply(memory));
        REQUIRE(memory.reads == 0);
        REQUIRE(hiddenMask(memory) == 0xF);
    }

    // Battleships detect from two tiles; every other type needs to be adjacent.
    REQUIRE(publish(rule(kSubBit, kBattleBit)) == 0);

    SECTION("a player that sees the unit natively and does not detect it loses the bit")
    {
        REQUIRE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x4);
    }

    SECTION("a live unit within one tile keeps the bit")
    {
        memory.unit(0, 0, 0, kWarrior, 0, 11, 6);
        REQUIRE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x5);
    }

    SECTION("a unit two tiles away keeps the bit only when its type is a detector")
    {
        memory.unit(0, 0, 0, kWarrior, 0, 12, 5);
        memory.unit(1, 0, 1, kBattleship, 0, 10, 7);
        REQUIRE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x6);
    }

    SECTION("a detector three tiles away does not keep the bit")
    {
        memory.unit(1, 0, 1, kBattleship, 0, 13, 5);
        memory.unit(3, 0, 3, kBattleship, 0, 10, 8);
        REQUIRE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x4);
    }

    SECTION("x wraps at the map width")
    {
        memory.unit(kHiddenPlayer, kHiddenSlot, kHiddenPlayer, kSubmarine, 0, 0, 5, 0xF);
        memory.unit(0, 0, 0, kWarrior, 0, 19, 4);
        memory.unit(1, 0, 1, kBattleship, 0, 18, 5);
        memory.unit(3, 0, 3, kBattleship, 0, 17, 5);
        REQUIRE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x7);
    }

    SECTION("a dead record or a record in the wrong block does not detect")
    {
        memory.unit(0, 0, 0, kWarrior, 0x80000000, 11, 5);
        memory.unit(1, 0, 3, kWarrior, 0, 11, 5);
        REQUIRE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x4);
    }

    SECTION("a live record without a type does not detect")
    {
        memory.unit(0, 0, 0, 0xFF, 0, 11, 6);
        REQUIRE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x4);
    }

    SECTION("a city of the player within one tile keeps the bit")
    {
        memory.tile(11, 6, 0x1, 1);
        // A city of a player that cannot see it, a plain tile of player 3 and a city two tiles away.
        memory.tile(9, 4, 0x1, 5);
        memory.tile(10, 4, 0x0, 3);
        memory.tile(12, 5, 0x1, 3);
        REQUIRE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x6);
    }

    SECTION("the owner and keep bits are never cleared and no bit is added")
    {
        memory.half(kKeepMasks + 2 * kHiddenPlayer, 0x5);
        memory.unit(kHiddenPlayer, kHiddenSlot, kHiddenPlayer, kSubmarine, 0, 10, 5, 0x7);
        REQUIRE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x5);
        REQUIRE_FALSE(apply(memory));
    }

    SECTION("a mask the native pass left unseen is untouched")
    {
        memory.unit(kHiddenPlayer, kHiddenSlot, kHiddenPlayer, kSubmarine, 0, 10, 5, 0x4);
        REQUIRE_FALSE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0x4);
    }

    SECTION("a type outside the hidden set is untouched")
    {
        memory.unit(kHiddenPlayer, kHiddenSlot, kHiddenPlayer, kWarrior, 0, 10, 5, 0xF);
        REQUIRE_FALSE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0xF);
    }

    SECTION("a dead record is untouched")
    {
        memory.unit(kHiddenPlayer, kHiddenSlot, kHiddenPlayer, kSubmarine, 0x80000000, 10, 5, 0xF);
        REQUIRE_FALSE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0xF);
    }

    SECTION("an address that is not a unit record's mask is refused")
    {
        REQUIRE_FALSE(ApplyVisibilityMask(memory, Memory::maskAddress(kHiddenPlayer, kHiddenSlot) + 2));
        REQUIRE_FALSE(ApplyVisibilityMask(memory, 0x830F2BF0));
        REQUIRE_FALSE(ApplyVisibilityMask(memory, 0));
        REQUIRE(hiddenMask(memory) == 0xF);
    }

    SECTION("an unreadable detection input keeps the native bit")
    {
        memory.bytes.erase(0x830E8790 + 40 * 11 + 5);
        REQUIRE_FALSE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0xF);
        memory = world();
        memory.bytes.erase(kKeepMasks + 2 * kHiddenPlayer);
        REQUIRE_FALSE(apply(memory));
        REQUIRE(hiddenMask(memory) == 0xF);
    }

    SECTION("an unreadable record is untouched")
    {
        memory.bytes.erase(Memory::maskAddress(kHiddenPlayer, kHiddenSlot) + 1);
        REQUIRE_FALSE(apply(memory));
    }
}

TEST_CASE("unit_stealth_cursor", "[ctest][unit-stealth-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    // The mask the visibility pass left: only the owner sees the Submarine.
    auto memory = world(0x4);

    SECTION("the rule off reads nothing")
    {
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, 0));
        REQUIRE(memory.reads == 0);
    }

    REQUIRE(publish(rule(kSubBit | kBattleBit)) == 0);

    SECTION("a tile whose units are all hidden from the cursor player is blind")
    {
        REQUIRE(HidesTileFromCursor(memory, 10, 5, 0));
        memory.unit(kHiddenPlayer, 9, kHiddenPlayer, kBattleship, 0, 10, 5, 0x4);
        REQUIRE(HidesTileFromCursor(memory, 10, 5, 0));
    }

    SECTION("a unit the cursor player sees natively or by detection is shown")
    {
        memory.unit(kHiddenPlayer, kHiddenSlot, kHiddenPlayer, kSubmarine, 0, 10, 5, 0x5);
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, 0));
        REQUIRE(HidesTileFromCursor(memory, 10, 5, 1));
    }

    SECTION("one visible unit on the tile shows the tile")
    {
        memory.unit(kHiddenPlayer, 9, kHiddenPlayer, kWarrior, 0, 10, 5, 0x4);
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, 0));
        memory.unit(kHiddenPlayer, 9, kHiddenPlayer, kBattleship, 0, 10, 5, 0x5);
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, 0));
    }

    SECTION("a city tile is never blind")
    {
        memory.tile(10, 5, 0x1, 2);
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, 0));
    }

    SECTION("an empty tile or a tile of only dead records is not blind")
    {
        REQUIRE_FALSE(HidesTileFromCursor(memory, 11, 5, 0));
        memory.unit(kHiddenPlayer, kHiddenSlot, kHiddenPlayer, kSubmarine, 0x80000000, 10, 5, 0x4);
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, 0));
    }

    SECTION("a dead record beside a hidden unit is ignored")
    {
        memory.unit(kHiddenPlayer, 9, kHiddenPlayer, kWarrior, 0x80000000, 10, 5, 0x4);
        REQUIRE(HidesTileFromCursor(memory, 10, 5, 0));
    }

    SECTION("the cursor player's own unit is never blind")
    {
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, kHiddenPlayer));
    }

    SECTION("a record counted outside its owner's block keeps the native answer")
    {
        memory.unit(0, 7, kHiddenPlayer, kSubmarine, 0, 10, 5, 0x4);
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, 0));
    }

    SECTION("an invalid tile, player or player count keeps the native answer")
    {
        REQUIRE_FALSE(HidesTileFromCursor(memory, -1, 5, 0));
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 16, 0));
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, -1));
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, 8));
        memory.word(kPlayerCountWord, 9);
        REQUIRE_FALSE(HidesTileFromCursor(memory, 10, 5, 0));
    }
}
