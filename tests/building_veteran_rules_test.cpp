#include "building_veteran_rules.h"
#include "registry_scope.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>
#include <new>
#include <rex/ppc.h>
#include <vector>

void ApplyBuildingVeteranRank(PPCRegister& rank, PPCRegister& type, PPCRegister& buildings);

using namespace rerevved::building_veteran;

namespace
{

constexpr uint32_t kHarbor   = kHarborBit;
constexpr uint32_t kBarracks = 0x2;

Rule rule(const char* provider = "test.veteran", const char* id = "harbor-veteran", int32_t classes = kClassShip, uint32_t buildings = kHarbor)
{
    Rule result{};
    result.structSize   = sizeof(result);
    result.buildingMask = buildings;
    result.classMask    = classes;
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

TEST_CASE("building_veteran_rules", "[ctest][building-veteran-rules][local-fast]")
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
        REQUIRE(NormalizeRequest(&(request = rule("", "harbor-veteran")), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule("test.veteran", "Harbor")), normalized) == kInvalidArgument);
        REQUIRE(NormalizeRequest(&(request = rule("-veteran", "harbor-veteran")), normalized) == kInvalidArgument);
        request = rule();
        std::memset(request.ruleId, 'a', sizeof(request.ruleId));
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        request             = rule();
        request.reserved[3] = 1;
        REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);

        request            = rule();
        request.structSize = sizeof(Rule) + 16;
        std::memset(request.providerId + std::strlen(request.providerId) + 1, 'x', 64 - std::strlen(request.providerId) - 1);
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        const auto clean = rule();
        REQUIRE(std::memcmp(&normalized, &clean, sizeof(Rule)) == 0);
    }

    SECTION("only a supported building and a single class are accepted")
    {
        Rule normalized{};
        for (const auto& request : { rule("a", "b", kClassShip, 0), rule("a", "b", kClassShip, kBarracks), rule("a", "b", kClassShip, kHarbor | kBarracks), rule("a", "b", 0), rule("a", "b", kClassShip | kClassPlane), rule("a", "b", 4), rule("a", "b", -1) })
        {
            REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
        }
        const auto plane = rule("a", "b", kClassPlane);
        REQUIRE(NormalizeRequest(&plane, normalized) == 0);
    }

    SECTION("published masks fold per class and never cross")
    {
        REQUIRE(publish(rule("test.veteran", "ships", kClassShip)) == 0);
        REQUIRE(IsEnabled());
        auto masks = EffectiveMasks();
        REQUIRE((masks.ship == kHarbor && masks.plane == 0));
        REQUIRE(publish(rule("other.veteran", "planes", kClassPlane)) == 0);
        masks = EffectiveMasks();
        REQUIRE((masks.ship == kHarbor && masks.plane == kHarbor));
        REQUIRE(RuleCount() == 2);
    }

    SECTION("an identical replay is idempotent and a changed request conflicts")
    {
        REQUIRE(publish(rule()) == 0);
        REQUIRE(publish(rule()) == 0);
        REQUIRE(RuleCount() == 1);
        REQUIRE(publish(rule("test.veteran", "harbor-veteran", kClassPlane)) == kConflict);
        REQUIRE(RuleCount() == 1);
        REQUIRE(EffectiveMasks().plane == 0);
    }

    SECTION("a replacement removes only its own records and clears the behavior")
    {
        REQUIRE(publish(rule("native.veteran", "harbor-veteran")) == 0);
        const Rule owned    = rule("lua.veteran", "harbor-veteran");
        const Rule retained = rule("native.veteran", "harbor-veteran");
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
        const Rule        second = rule("test.veteran", "harbor-veteran-2");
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

TEST_CASE("building_veteran_rank_decision", "[ctest][building-veteran-rules]")
{
    const Masks ships{ kHarbor, 0 };
    const Masks planes{ 0, kHarbor };
    const Masks both{ kHarbor, kHarbor };

    SECTION("a ship produced in a Harbor city starts at Veteran")
    {
        for (const int32_t type : { 19, 20, 21, 22, 23 })
        {
            INFO("type " << type);
            REQUIRE(VeteranRank(ships, type, kHarbor, 1) == 2);
            REQUIRE(VeteranRank(ships, type, kHarbor | kBarracks, 1) == 2);
            REQUIRE(VeteranRank(ships, type, kHarbor, 0) == 2);
        }
    }

    SECTION("a city without the Harbor keeps the native rank")
    {
        REQUIRE(VeteranRank(ships, 22, 0, 1) == 1);
        REQUIRE(VeteranRank(ships, 22, kBarracks, 1) == 1);
        REQUIRE(VeteranRank(ships, 22, ~kHarbor, 1) == 1);
    }

    SECTION("a land unit is never touched")
    {
        for (const int32_t type : { 0, 5, 6, 14, 18 })
        {
            INFO("type " << type);
            REQUIRE(VeteranRank(both, type, kHarbor, 1) == 1);
            REQUIRE(VeteranRank(both, type, kHarbor, 0) == 0);
        }
    }

    SECTION("a plane follows only a plane rule")
    {
        REQUIRE(VeteranRank(ships, 25, kHarbor, 1) == 1);
        REQUIRE(VeteranRank(ships, 26, kHarbor, 1) == 1);
        REQUIRE(VeteranRank(planes, 25, kHarbor, 1) == 2);
        REQUIRE(VeteranRank(planes, 26, kHarbor, 1) == 2);
        REQUIRE(VeteranRank(planes, 22, kHarbor, 1) == 1);
    }

    SECTION("a type outside both classes stays native")
    {
        for (const int32_t type : { -1, 24, 27, 28, 127 })
        {
            INFO("type " << type);
            REQUIRE(VeteranRank(both, type, kHarbor, 1) == 1);
        }
    }

    SECTION("a rank at or above Veteran is unchanged")
    {
        REQUIRE(VeteranRank(ships, 22, kHarbor, 2) == 2);
        REQUIRE(VeteranRank(ships, 22, kHarbor, 3) == 3);
    }

    SECTION("with no rule every input returns the native rank")
    {
        for (const int32_t type : { 5, 19, 22, 25, 27 })
        {
            for (const int32_t rank : { 0, 1, 2, 3 })
            {
                REQUIRE(VeteranRank(Masks{}, type, kHarbor, rank) == rank);
            }
        }
    }
}

TEST_CASE("building_veteran_hook_register_contract", "[ctest][building-veteran-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 run = [](int32_t rank, int32_t unitType, uint32_t buildings)
    {
        PPCRegister r10{}, r25{}, r5{};
        r10.s64 = rank;
        r25.s64 = unitType;
        r5.u64  = buildings;
        ApplyBuildingVeteranRank(r10, r25, r5);
        REQUIRE((r25.s64 == unitType && r5.u64 == buildings));
        return r10.s64;
    };

    SECTION("with no rule the rank register is untouched")
    {
        REQUIRE(run(1, 22, kHarbor) == 1);
    }

    SECTION("a published ship rule raises a ship rank in a Harbor city")
    {
        REQUIRE(publish(rule()) == 0);
        REQUIRE(run(1, 22, kHarbor) == 2);
        REQUIRE(run(1, 22, kBarracks) == 1);
        REQUIRE(run(1, 5, kHarbor) == 1);
        REQUIRE(run(2, 22, kHarbor) == 2);
    }

    SECTION("the upper word of the building register is ignored")
    {
        REQUIRE(publish(rule()) == 0);
        PPCRegister r10{}, r25{}, r5{};
        r10.s64 = 1;
        r25.s64 = 22;
        r5.u64  = 0xFFFFFFFF00000000ull | kBarracks;
        ApplyBuildingVeteranRank(r10, r25, r5);
        REQUIRE(r10.s64 == 1);
    }
}
