#include "naval_air_rank_rules.h"
#include "registry_scope.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <vector>

using namespace rerevved::naval_air_rank;

namespace
{

Rule rule(const char* provider = "test.rank", const char* id = "rank-gain")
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

class Memory final : public World
{
public:
    std::map<uint32_t, uint8_t> bytes;
    int                         reads = 0;

    static uint32_t unitAddress(uint32_t player, uint32_t slot)
    {
        return 0x830F2BF0 + 0x54 * (256 * player + slot);
    }

    void unit(uint32_t player, uint32_t slot, uint8_t owner, uint8_t type)
    {
        const uint32_t address = unitAddress(player, slot);
        for (uint32_t i = 0; i < 0x54; ++i)
        {
            bytes[address + i] = 0;
        }
        bytes[address]     = owner;
        bytes[address + 1] = type;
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
};

constexpr uint32_t offsetOf(uint32_t player, uint32_t slot)
{
    return 0x54 * (256 * player + slot);
}

} // namespace

TEST_CASE("naval_air_rank_rules", "[ctest][naval-air-rank-rules][local-fast]")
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
        REQUIRE(NormalizeRequest(&(request = rule("", "rank-gain")), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule("test.rank", "Rank")), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule("-rank", "rank-gain")), normalized) == kInvalidArgument);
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
        REQUIRE(publish(rule("test.rank", "rank-gain-2")) == 0);
        REQUIRE(RuleCount() == 2);
        REQUIRE(publish(rule("other.rank", "rank-gain")) == 0);
        REQUIRE(RuleCount() == 3);
    }

    SECTION("a replacement removes only its own records and clears the behavior")
    {
        REQUIRE(publish(rule("native.rank", "rank-gain")) == 0);
        const Rule owned    = rule("lua.rank", "rank-gain");
        const Rule retained = rule("native.rank", "rank-gain");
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
        const Rule        second = rule("test.rank", "rank-gain-2");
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

TEST_CASE("naval_air_rank_gate_decision", "[ctest][naval-air-rank-rules]")
{
    // Definition flag words at +0x50 for the ship and plane types: Submarine
    // 0xA, Galley 0x12, Galleon, Cruiser and Battleship 0x1A, Bomber 0xC, Fighter 0x200C.
    struct Row
    {
        int32_t  type;
        uint32_t flags;
    };

    constexpr Row eligible[] = { { 19, 0xA }, { 20, 0x12 }, { 21, 0x1A }, { 22, 0x1A }, { 23, 0x1A }, { 25, 0xC }, { 26, 0x200C } };

    SECTION("each ship and plane type passes with the rule on")
    {
        for (const auto& row : eligible)
        {
            INFO("type " << row.type);
            REQUIRE(RankEligibleType(row.type));
            REQUIRE((row.flags & 0x6) != 0);
            REQUIRE(RankGateFlags(true, row.type, row.flags & 0x6) == 0);
            REQUIRE(RankGateFlags(true, row.type, row.flags) == 0);
        }
    }

    SECTION("with the rule off every type keeps the native masked flags")
    {
        for (const auto& row : eligible)
        {
            INFO("type " << row.type);
            REQUIRE(RankGateFlags(false, row.type, row.flags) == (row.flags & 0x6));
        }
        REQUIRE(RankGateFlags(false, 6, 0x40120) == 0);
        REQUIRE(RankGateFlags(false, 27, 0x20044) == 4);
    }

    SECTION("ICBM and every other type keep the native result")
    {
        REQUIRE_FALSE(RankEligibleType(27));
        REQUIRE(RankGateFlags(true, 27, 0x20044) == 4);
        REQUIRE(RankGateFlags(true, 6, 0x40120) == 0);
        REQUIRE(RankGateFlags(true, 7, 0x20) == 0);
        REQUIRE(RankGateFlags(true, 28, 0x90040) == 0);
        for (const int32_t type : { -128, -1, 0, 6, 7, 18, 24, 27, 28, 37, 38, 127 })
        {
            INFO("type " << type);
            REQUIRE_FALSE(RankEligibleType(type));
            REQUIRE(RankGateFlags(true, type, 0x6) == 0x6);
            REQUIRE(RankGateFlags(true, type, 0x2) == 0x2);
            REQUIRE(RankGateFlags(true, type, 0x4) == 0x4);
        }
    }

    SECTION("only the blocking bits are returned")
    {
        REQUIRE(RankGateFlags(false, 27, 0xFFFFFFFF) == 0x6);
        REQUIRE(RankGateFlags(true, 27, 0xFFFFFFF9) == 0);
    }
}

TEST_CASE("naval_air_rank_veteran_action", "[ctest][naval-air-rank-rules]")
{
    // Player 1 slot 3 holds a Galleon (type 21) and slot 4 a Warrior (type 6).
    Memory memory;
    memory.unit(1, 3, 1, 21);
    memory.unit(1, 4, 1, 6);
    memory.unit(1, 5, 1, 27);
    memory.unit(1, 6, 1, 26);
    memory.unit(7, 255, 7, 25);

    SECTION("eligible types skip the action store")
    {
        REQUIRE(SkipsVeteranAction(memory, offsetOf(1, 3)));
        REQUIRE(SkipsVeteranAction(memory, offsetOf(1, 6)));
        REQUIRE(SkipsVeteranAction(memory, offsetOf(7, 255)));
    }

    SECTION("a land unit and an ICBM keep the native action")
    {
        REQUIRE_FALSE(SkipsVeteranAction(memory, offsetOf(1, 4)));
        REQUIRE_FALSE(SkipsVeteranAction(memory, offsetOf(1, 5)));
    }

    SECTION("an unusable record keeps the native action")
    {
        REQUIRE_FALSE(SkipsVeteranAction(memory, offsetOf(1, 3) + 1));
        REQUIRE_FALSE(SkipsVeteranAction(memory, offsetOf(8, 0)));
        REQUIRE_FALSE(SkipsVeteranAction(memory, offsetOf(1, 9)));
        memory.unit(1, 3, 2, 21);
        REQUIRE_FALSE(SkipsVeteranAction(memory, offsetOf(1, 3)));
        memory.unit(1, 3, 0xFF, 0xFF);
        REQUIRE_FALSE(SkipsVeteranAction(memory, offsetOf(1, 3)));
    }
}
