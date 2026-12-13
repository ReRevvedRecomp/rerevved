#include "naval_air_rank_rules.h"
#include "registry_scope.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>
#include <new>
#include <vector>

using namespace rerevved::naval_air_rank;

namespace
{

Rule rule(const char* provider = "test.rank", const char* id = "rank-gain", int32_t classes = 0)
{
    Rule result{};
    result.structSize = sizeof(result);
    result.classMask  = classes;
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
        request.reserved[4] = 1;
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule("test.rank", "rank-gain", 4)), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule("test.rank", "rank-gain", -1)), normalized) == kInvalidArgument);

        request            = rule();
        request.structSize = sizeof(Rule) + 16;
        std::memset(request.providerId + std::strlen(request.providerId) + 1, 'x', 64 - std::strlen(request.providerId) - 1);
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        const auto clean = rule("test.rank", "rank-gain", kClassAll);
        REQUIRE(std::memcmp(&normalized, &clean, sizeof(Rule)) == 0);
    }

    SECTION("an unset class mask normalizes to both classes")
    {
        Rule       normalized{};
        const auto request = rule();
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        REQUIRE(normalized.classMask == kClassAll);
        REQUIRE(publish(rule()) == 0);
        REQUIRE(EnabledClasses() == kClassAll);
        REQUIRE(publish(rule("test.rank", "rank-gain", kClassAll)) == 0);
        REQUIRE(RuleCount() == 1);
    }

    SECTION("published masks union and an unrelated class stays off")
    {
        REQUIRE(publish(rule("test.rank", "ships", kClassShip)) == 0);
        REQUIRE(IsEnabled());
        REQUIRE(EnabledClasses() == kClassShip);
        REQUIRE(publish(rule("test.rank", "planes", kClassPlane)) == 0);
        REQUIRE(EnabledClasses() == kClassAll);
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
        const Rule owned    = rule("lua.rank", "rank-gain", kClassAll);
        const Rule retained = rule("native.rank", "rank-gain", kClassAll);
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
            REQUIRE(RankGateFlags(kClassAll, row.type, row.flags & 0x6) == 0);
            REQUIRE(RankGateFlags(kClassAll, row.type, row.flags) == 0);
        }
    }

    SECTION("with the rule off every type keeps the native masked flags")
    {
        for (const auto& row : eligible)
        {
            INFO("type " << row.type);
            REQUIRE(RankGateFlags(0, row.type, row.flags) == (row.flags & 0x6));
        }
        REQUIRE(RankGateFlags(0, 6, 0x40120) == 0);
        REQUIRE(RankGateFlags(0, 27, 0x20044) == 4);
    }

    SECTION("ICBM and every other type keep the native result")
    {
        REQUIRE_FALSE(RankEligibleType(27));
        REQUIRE(RankGateFlags(kClassAll, 27, 0x20044) == 4);
        REQUIRE(RankGateFlags(kClassAll, 6, 0x40120) == 0);
        REQUIRE(RankGateFlags(kClassAll, 7, 0x20) == 0);
        REQUIRE(RankGateFlags(kClassAll, 28, 0x90040) == 0);
        for (const int32_t type : { -128, -1, 0, 6, 7, 18, 24, 27, 28, 37, 38, 127 })
        {
            INFO("type " << type);
            REQUIRE_FALSE(RankEligibleType(type));
            REQUIRE(RankGateFlags(kClassAll, type, 0x6) == 0x6);
            REQUIRE(RankGateFlags(kClassAll, type, 0x2) == 0x2);
            REQUIRE(RankGateFlags(kClassAll, type, 0x4) == 0x4);
        }
    }

    SECTION("only the blocking bits are returned")
    {
        REQUIRE(RankGateFlags(0, 27, 0xFFFFFFFF) == 0x6);
        REQUIRE(RankGateFlags(kClassAll, 27, 0xFFFFFFF9) == 0);
    }
}

TEST_CASE("naval_air_rank_class_gate", "[ctest][naval-air-rank-rules]")
{
    constexpr uint32_t kBlocked = 0x6;
    const int32_t      ships[]  = { 19, 20, 21, 22, 23 };
    const int32_t      planes[] = { 25, 26 };

    SECTION("ship rank acts for ships only")
    {
        for (const int32_t type : ships)
        {
            INFO("type " << type);
            REQUIRE(RankGateFlags(kClassShip, type, 0x1A) == 0);
        }
        for (const int32_t type : planes)
        {
            INFO("type " << type);
            REQUIRE(RankGateFlags(kClassShip, type, 0x200C) == (0x200C & kBlocked));
        }
        REQUIRE(PromotionClip(kClassShip, 2, 19, 69) == 61);
        REQUIRE(PromotionClip(kClassShip, 2, 25, 69) == 69);
    }

    SECTION("plane rank acts for planes only")
    {
        for (const int32_t type : planes)
        {
            INFO("type " << type);
            REQUIRE(RankGateFlags(kClassPlane, type, 0x200C) == 0);
        }
        for (const int32_t type : ships)
        {
            INFO("type " << type);
            REQUIRE(RankGateFlags(kClassPlane, type, 0x1A) == (0x1A & kBlocked));
        }
        REQUIRE(PromotionClip(kClassPlane, 2, 26, 69) == 2);
        REQUIRE(PromotionClip(kClassPlane, 2, 20, 69) == 69);
    }
}

TEST_CASE("naval_air_rank_promotion_clip", "[ctest][naval-air-rank-rules]")
{
    SECTION("Submarine and Galley play the dance clip for the Veteran action")
    {
        REQUIRE(PromotionClip(kClassAll, 2, 19, 69) == 61);
        REQUIRE(PromotionClip(kClassAll, 2, 20, 69) == 61);
    }

    SECTION("Bomber and Fighter play the fidget clip for the Veteran action")
    {
        REQUIRE(PromotionClip(kClassAll, 2, 25, 69) == 2);
        REQUIRE(PromotionClip(kClassAll, 2, 26, 69) == 2);
    }

    SECTION("every other case keeps the native clip")
    {
        REQUIRE(PromotionClip(kClassAll, 2, 21, 69) == 69);
        REQUIRE(PromotionClip(kClassAll, 2, 6, 69) == 69);
        REQUIRE(PromotionClip(kClassAll, 2, 27, 69) == 69);
        REQUIRE(PromotionClip(kClassAll, 1, 20, 10) == 10);
        REQUIRE(PromotionClip(kClassAll, 9, 20, 61) == 61);
        REQUIRE(PromotionClip(kClassAll, 2, 26, 1069) == 1069);
        REQUIRE(PromotionClip(0, 2, 20, 69) == 69);
        REQUIRE(PromotionClip(0, 2, 26, 69) == 69);
    }
}
