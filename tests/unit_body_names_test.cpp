#include "unit_body_names.h"

#include "registry_scope.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <span>
#include <string>
#include <vector>

using namespace rerevved::unit_body_names;

namespace
{

Rule request(const char* ruleId, int32_t identity, const std::string& body)
{
    Rule rule{};
    rule.structSize = sizeof(rule);
    std::strcpy(rule.providerId, "test.body");
    std::strcpy(rule.ruleId, ruleId);
    rule.identity = identity;
    std::memcpy(rule.body, body.data(), std::min(body.size(), sizeof(rule.body) - 1));
    return rule;
}

int32_t normalize(const Rule& rule, Rule& normalized)
{
    return NormalizeRequest(&rule, normalized);
}

int32_t publish(const std::vector<Rule>& requests)
{
    std::vector<Rule> candidate;
    size_t            failing = 0;
    const auto        lock    = AcquirePublicationLock();
    const auto        status  = BuildCandidate(requests, candidate, failing);
    if (status == 0)
    {
        CommitCandidate(candidate);
    }
    return status;
}

} // namespace

TEST_CASE("unit_body_names_selection", "[ctest][unit-body-names][local-fast]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;

    UNSCOPED_INFO("no rule keeps the native body");
    REQUIRE(SelectBodyName(CIVILIZATION_CHINESE, UNIT_TYPE_ARCHER).empty());

    Rule body{};
    REQUIRE(NormalizeRequest(nullptr, body) == kInvalidArgument);
    REQUIRE(normalize(request("body", UNIT_IDENTITY_CHU_KO_NU, "chu_ko_nu.xml"), body) == 0);
    REQUIRE(publish({ body }) == 0);

    UNSCOPED_INFO("the Chu-Ko-Nu takes the named body");
    REQUIRE(SelectBodyName(CIVILIZATION_CHINESE, UNIT_TYPE_ARCHER) == "chu_ko_nu.xml");
    UNSCOPED_INFO("other Archers and other Chinese units keep the native body");
    REQUIRE(SelectBodyName(CIVILIZATION_SPANISH, UNIT_TYPE_ARCHER).empty());
    REQUIRE(SelectBodyName(CIVILIZATION_ENGLISH, UNIT_TYPE_ARCHER).empty());
    REQUIRE(SelectBodyName(CIVILIZATION_CHINESE, UNIT_TYPE_LEGION).empty());
    UNSCOPED_INFO("IDs outside the catalog keep the native body");
    REQUIRE(SelectBodyName(CIVILIZATION_COUNT, UNIT_TYPE_ARCHER).empty());
    REQUIRE(SelectBodyName(CIVILIZATION_CHINESE, -1).empty());

    UNSCOPED_INFO("the same request again is accepted, a second body for the identity conflicts");
    REQUIRE(publish({ body }) == 0);
    Rule other{};
    REQUIRE(normalize(request("other", UNIT_IDENTITY_CHU_KO_NU, "other.xml"), other) == 0);
    REQUIRE(publish({ other }) == kConflict);
    REQUIRE((RuleCount() == 1 && SelectBodyName(CIVILIZATION_CHINESE, UNIT_TYPE_ARCHER) == "chu_ko_nu.xml"));

    UNSCOPED_INFO("a rule ID already naming a body for another identity conflicts");
    Rule moved{};
    REQUIRE(normalize(request("body", UNIT_IDENTITY_HOPLITE, "hoplite_body.xml"), moved) == 0);
    REQUIRE(publish({ moved }) == kConflict);
    REQUIRE((RuleCount() == 1 && SelectBodyName(CIVILIZATION_GREEK, UNIT_TYPE_PHALANX).empty()));

    UNSCOPED_INFO("an exclusive replacement refuses a rule it does not own and takes one it removes");
    {
        std::vector<Rule> candidate;
        size_t            failing = 7;
        const auto        lock    = AcquirePublicationLock();
        REQUIRE(BuildCandidate(std::span(&body, 1), candidate, failing, nullptr, {}, true) == kConflict);
        REQUIRE(failing == 0);
        REQUIRE(BuildCandidate(std::span(&body, 1), candidate, failing, nullptr, std::span(&body, 1), true) == 0);
        REQUIRE(candidate.size() == 1);
    }

    UNSCOPED_INFO("a request needs a named identity");
    Rule ignored{};
    REQUIRE(normalize(request("base", UNIT_IDENTITY_BASE, "a.xml"), ignored) == kInvalidArgument);
    REQUIRE(normalize(request("count", UNIT_IDENTITY_COUNT, "a.xml"), ignored) == kInvalidArgument);

    UNSCOPED_INFO("a name must be a plain manifest file name");
    REQUIRE(IsBodyNameValid("chu_ko_nu.xml"));
    REQUIRE(IsBodyNameValid(std::string(59, 'a') + ".xml"));
    for (const std::string& refused : { std::string(".xml"), std::string("Rifleman"), std::string("Rifleman.kfm"), std::string("..\\Rifleman.xml"), std::string("a/b.xml"), std::string("a b.xml"), std::string("a.b.xml"), std::string(60, 'a') + ".xml" })
    {
        UNSCOPED_INFO(refused);
        REQUIRE_FALSE(IsBodyNameValid(refused));
        REQUIRE(normalize(request("bad", UNIT_IDENTITY_CHU_KO_NU, refused), ignored) == kInvalidArgument);
    }
}
