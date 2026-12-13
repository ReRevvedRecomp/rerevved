#include "naval_air_rank_rules.h"
#include "naval_air_upgrade_rules.h"
#include "registry_scope.hpp"

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace rerevved::naval_air_upgrade;

namespace
{

Rule rule(const char* id, int32_t unitClass, int32_t slot, int32_t effect = kEffectMovement, int32_t amount = 3, int32_t against = kAgainstNone, const char* provider = "test.upgrade")
{
    Rule result{};
    result.structSize = sizeof(result);
    std::snprintf(result.providerId, sizeof(result.providerId), "%s", provider);
    std::snprintf(result.ruleId, sizeof(result.ruleId), "%s", id);
    result.unitClass = unitClass;
    result.slot      = slot;
    result.icon      = slot;
    result.effect    = effect;
    result.amount    = amount;
    result.against   = against;
    std::snprintf(result.name, sizeof(result.name), "Name %d", slot);
    std::snprintf(result.moniker, sizeof(result.moniker), "Moniker %d", slot);
    std::snprintf(result.description, sizeof(result.description), "Description %d", slot);
    return result;
}

int32_t publishAll(std::span<const Rule> requests)
{
    std::vector<Rule> normalized;
    for (const auto& request : requests)
    {
        Rule       item{};
        const auto status = NormalizeRequest(&request, item);
        if (status != 0)
        {
            return status;
        }
        normalized.push_back(item);
    }
    auto              lock = AcquirePublicationLock();
    std::vector<Rule> candidate;
    size_t            offset = 0;
    const auto        result = BuildCandidate(normalized, candidate, offset);
    if (result == 0)
    {
        CommitCandidate(candidate);
    }
    return result;
}

int32_t publish(const Rule& request)
{
    return publishAll(std::span(&request, 1));
}

void publishFixture()
{
    const Rule rules[] = {
        rule("ship-a", kClassShip, 0), rule("ship-b", kClassShip, 2), rule("ship-c", kClassShip, 5), rule("plane-a", kClassPlane, 1)
    };
    REQUIRE(publishAll(rules) == 0);
}

void enableRank(int32_t classes = 0)
{
    rerevved::naval_air_rank::Rule request{};
    request.structSize = sizeof(request);
    request.classMask  = classes;
    std::snprintf(request.providerId, sizeof(request.providerId), "test.rank");
    std::snprintf(request.ruleId, sizeof(request.ruleId), "rank-gain");
    rerevved::naval_air_rank::Rule normalized{};
    REQUIRE(rerevved::naval_air_rank::NormalizeRequest(&request, normalized) == 0);
    auto                                        lock = rerevved::naval_air_rank::AcquirePublicationLock();
    std::vector<rerevved::naval_air_rank::Rule> candidate;
    size_t                                      offset = 0;
    REQUIRE(rerevved::naval_air_rank::BuildCandidate(std::span(&normalized, 1), candidate, offset) == 0);
    rerevved::naval_air_rank::CommitCandidate(candidate);
}

class Memory final : public World
{
public:
    std::map<uint32_t, uint8_t> bytes;

    static uint32_t offsetOf(uint32_t player, uint32_t slot)
    {
        return 0x54 * (256 * player + slot);
    }

    void unit(uint32_t player, uint32_t slot, uint8_t type, uint32_t word = 0, uint8_t owner = 0xFF)
    {
        const uint32_t address = 0x830F2BF0 + offsetOf(player, slot);
        for (uint32_t i = 0; i < 0x54; ++i)
        {
            bytes[address + i] = 0;
        }
        bytes[address]     = owner == 0xFF ? static_cast<uint8_t>(player) : owner;
        bytes[address + 1] = type;
        for (uint32_t i = 0; i < 4; ++i)
        {
            bytes[address + 0x10 + i] = static_cast<uint8_t>(word >> (24 - 8 * i));
        }
    }

    bool Read(uint32_t address, void* out, uint32_t size) override
    {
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

    bool Write(uint32_t address, const void* data, uint32_t size) override
    {
        const auto* source = static_cast<const uint8_t*>(data);
        for (uint32_t i = 0; i < size; ++i)
        {
            if (!bytes.contains(address + i))
            {
                return false;
            }
        }
        for (uint32_t i = 0; i < size; ++i)
        {
            bytes[address + i] = source[i];
        }
        return true;
    }

    void put(uint32_t address, uint32_t value, uint32_t size)
    {
        for (uint32_t i = 0; i < size; ++i)
        {
            bytes[address + i] = static_cast<uint8_t>(value >> (8 * (size - 1 - i)));
        }
    }

    void place(uint32_t player, uint32_t slot, int16_t x, int16_t y)
    {
        const uint32_t address = 0x830F2BF0 + offsetOf(player, slot);
        put(address + 0x1C, static_cast<uint16_t>(x), 2);
        put(address + 0x1E, static_cast<uint16_t>(y), 2);
    }

    void movement(uint32_t player, uint32_t slot, uint8_t value)
    {
        bytes[0x830F2BF0 + offsetOf(player, slot) + 2] = value;
    }

    uint8_t movement(uint32_t player, uint32_t slot)
    {
        return bytes[0x830F2BF0 + offsetOf(player, slot) + 2];
    }

    void rank(uint32_t player, uint32_t slot, uint8_t value)
    {
        bytes[0x830F2BF0 + offsetOf(player, slot) + 5] = value;
    }

    uint8_t rank(uint32_t player, uint32_t slot)
    {
        return bytes[0x830F2BF0 + offsetOf(player, slot) + 5];
    }

    uint32_t word(uint32_t player, uint32_t slot)
    {
        const uint32_t address = 0x830F2BF0 + offsetOf(player, slot) + 0x10;
        return (uint32_t{ bytes[address] } << 24) | (uint32_t{ bytes[address + 1] } << 16) | (uint32_t{ bytes[address + 2] } << 8) | bytes[address + 3];
    }

    void definition(int32_t type, uint32_t flags)
    {
        put(0x82F700D8 + 148 * static_cast<uint32_t>(type) + 0x50, flags, 4);
    }

    void map(uint32_t width, uint32_t height)
    {
        put(0x82F77364, width, 4);
        put(0x82F77448, height, 4);
    }

    void tile(uint32_t x, uint32_t y, uint16_t flags)
    {
        put(0x8312A608 + 2 * (40 * x + y), flags, 2);
    }
};

constexpr uint32_t bit(int32_t index)
{
    return 1u << index;
}

} // namespace

TEST_CASE("naval_air_upgrade_rules", "[ctest][naval-air-upgrade-rules][local-fast]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    REQUIRE_FALSE(IsEnabled());
    REQUIRE(RuleCount() == 0);
    REQUIRE(Current() == nullptr);

    SECTION("a request is validated field by field and its tails are normalized")
    {
        Rule normalized{};
        REQUIRE(NormalizeRequest(nullptr, normalized) == kInvalidArgument);
        const auto rejected = [&](const Rule& request, const char* reason)
        {
            INFO(reason);
            REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
            REQUIRE((InvalidReason(request) != nullptr || std::strcmp(reason, "identity") == 0));
        };
        auto request = rule("a", kClassShip, 0);
        REQUIRE(InvalidReason(request) == nullptr);
        request.structSize = sizeof(Rule) - 1;
        rejected(request, "identity");
        rejected(rule("Upper", kClassShip, 0), "identity");
        rejected(rule("a", kClassShip, 0, kEffectMovement, 3, kAgainstNone, ""), "identity");
        rejected(rule("a", 2, 0), "class");
        rejected(rule("a", -1, 0), "class");
        rejected(rule("a", kClassShip, 6), "slot");
        rejected(rule("a", kClassShip, -1), "slot");
        request      = rule("a", kClassShip, 0);
        request.icon = kIconPackage;
        rejected(request, "package icon without a key");
        request.icon = kIconPackage + 1;
        rejected(request, "icon past the package position");
        request.icon = -1;
        rejected(request, "icon");
        rejected(rule("a", kClassShip, 0, 0), "effect");
        rejected(rule("a", kClassShip, 0, kEffectCapturePercent + 1), "effect");
        rejected(rule("a", kClassShip, 0, kEffectAttackPercent, 50, 6), "against");
        rejected(rule("a", kClassShip, 0, kEffectMovement, kMaxAmount + 1), "amount");
        rejected(rule("a", kClassShip, 0, kEffectMovement, -kMaxAmount - 1), "amount");
        rejected(rule("a", kClassShip, 0, kEffectAttackPercent, 50, kAgainstNone), "percent needs a target");
        rejected(rule("a", kClassShip, 0, kEffectDefensePercent, 50, kAgainstNone), "percent needs a target");
        rejected(rule("a", kClassShip, 0, kEffectDefensePercent, 50, kAgainstCity), "defense against a city");
        rejected(rule("a", kClassShip, 0, kEffectMovement, 3, kAgainstAny), "movement carries no target");
        rejected(rule("a", kClassShip, 0, kEffectNavalSupportPercent, 50, kAgainstShip), "support carries no target");
        rejected(rule("a", kClassPlane, 0, kEffectCapturePercent, 50), "capture is a ship effect");
        rejected(rule("a", kClassShip, 0, kEffectCapturePercent, 50, kAgainstShip), "capture carries no target");
        rejected(rule("a", kClassShip, 0, kEffectCapturePercent, 0), "capture amount 0");
        rejected(rule("a", kClassShip, 0, kEffectCapturePercent, -5), "capture amount below 0");
        rejected(rule("a", kClassShip, 0, kEffectCapturePercent, 101), "capture amount 101");
        rejected(rule("a", kClassShip, 0, kEffectCapturePercent, kMaxAmount + 1), "capture amount past the range");
        REQUIRE(InvalidReason(rule("a", kClassShip, 0, kEffectCapturePercent, 1)) == nullptr);
        REQUIRE(InvalidReason(rule("a", kClassShip, 0, kEffectCapturePercent, 100)) == nullptr);
        REQUIRE(std::strcmp(InvalidReason(rule("a", kClassPlane, 0, kEffectCapturePercent, 50)), "class: capture_percent requires ship") == 0);
        REQUIRE(std::strcmp(InvalidReason(rule("a", kClassShip, 0, kEffectCapturePercent, 101)), "amount: expected 1..100 for capture_percent") == 0);
        request            = rule("a", kClassShip, 0);
        request.iconKey[0] = 'x';
        rejected(request, "key on a native icon");
        request         = rule("a", kClassShip, 0);
        request.name[0] = '\0';
        rejected(request, "empty name");
        request = rule("a", kClassShip, 0);
        std::memset(request.name, 'x', kMaxNameLength + 1);
        rejected(request, "long name");
        request = rule("a", kClassShip, 0);
        std::memset(request.name, 'x', sizeof(request.name));
        rejected(request, "unterminated name");
        request            = rule("a", kClassShip, 0);
        request.moniker[1] = '\x7F';
        rejected(request, "control byte in moniker");
        request = rule("a", kClassShip, 0);
        std::memset(request.description, 'y', kMaxDescriptionLength + 1);
        request.description[kMaxDescriptionLength + 1] = '\0';
        rejected(request, "long description");
        request                = rule("a", kClassShip, 0);
        request.description[0] = static_cast<char>(0xC3);
        rejected(request, "non-ASCII description");

        REQUIRE(NormalizeRequest(&(request = rule("a", kClassShip, 0, kEffectAttackPercent, 50, kAgainstCity)), normalized) == 0);
        REQUIRE(NormalizeRequest(&(request = rule("a", kClassPlane, 5, kEffectDefensePercent, -20, kAgainstAir)), normalized) == 0);
        request = rule("a", kClassShip, 0);
        std::memset(request.name + std::strlen(request.name) + 1, 'x', sizeof(request.name) - std::strlen(request.name) - 1);
        std::memset(request.description + std::strlen(request.description) + 1, 'x', sizeof(request.description) - std::strlen(request.description) - 1);
        request.structSize = sizeof(Rule) + 8;
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        const auto clean = rule("a", kClassShip, 0);
        REQUIRE(std::memcmp(&normalized, &clean, sizeof(Rule)) == 0);
    }

    SECTION("an icon is a native position or a package key")
    {
        // The registry compares records bytewise, so the key must not grow the record.
        static_assert(sizeof(Rule) == 372);
        const auto packageRule = [](const char* key)
        {
            auto request = rule("a", kClassShip, 0);
            request.icon = kIconPackage;
            std::snprintf(request.iconKey, sizeof(request.iconKey), "%s", key);
            return request;
        };
        const auto rejected = [&](const Rule& request)
        {
            Rule normalized{};
            REQUIRE(NormalizeRequest(&request, normalized) == kInvalidArgument);
            REQUIRE(std::strcmp(InvalidReason(request), "icon: invalid") == 0);
        };
        Rule normalized{};
        for (const char* key : { "nau_ship_armor", "a", "0", "_", "blitz" })
        {
            INFO(key);
            const auto request = packageRule(key);
            REQUIRE(NormalizeRequest(&request, normalized) == 0);
            REQUIRE((normalized.icon == kIconPackage && std::strcmp(normalized.iconKey, key) == 0));
        }
        const std::string longest(kMaxIconKeyLength, 'z');
        const auto        longestRule = packageRule(longest.c_str());
        REQUIRE(NormalizeRequest(&longestRule, normalized) == 0);
        REQUIRE(longest == normalized.iconKey);

        rejected(packageRule(""));
        rejected(packageRule("Infiltration"));
        rejected(packageRule("ship-armor"));
        rejected(packageRule("ship armor"));
        auto request = packageRule("a");
        std::memset(request.iconKey, 'a', sizeof(request.iconKey));
        rejected(request);
        request      = packageRule("a");
        request.icon = 3;
        rejected(request);

        request = packageRule("armor");
        std::memset(request.iconKey + 6, 'x', sizeof(request.iconKey) - 6);
        REQUIRE(NormalizeRequest(&request, normalized) == 0);
        const auto clean = packageRule("armor");
        REQUIRE(std::memcmp(&normalized, &clean, sizeof(Rule)) == 0);

        REQUIRE((IsValidIconKey("nau_ship_armor") && IsValidIconKey(longest) && !IsValidIconKey(longest + "z") && !IsValidIconKey("") && !IsValidIconKey("Scout")));
    }

    SECTION("two rules that differ only in the package key conflict")
    {
        auto first = rule("ship-a", kClassShip, 0);
        first.icon = kIconPackage;
        std::snprintf(first.iconKey, sizeof(first.iconKey), "nau_ship_armor");
        REQUIRE(publish(first) == 0);
        const Rule* held = Current()->Find(kClassShip, 0);
        REQUIRE((held != nullptr && held->icon == kIconPackage && std::strcmp(held->iconKey, "nau_ship_armor") == 0));
        REQUIRE(publish(first) == 0);
        auto other = first;
        std::snprintf(other.iconKey, sizeof(other.iconKey), "nau_ship_guns");
        REQUIRE(publish(other) == kConflict);
        REQUIRE(std::strcmp(Current()->Find(kClassShip, 0)->iconKey, "nau_ship_armor") == 0);
    }

    SECTION("publication fills the snapshot and an identical replay is idempotent")
    {
        REQUIRE(publish(rule("ship-a", kClassShip, 3, kEffectAttackPercent, 50, kAgainstCity)) == 0);
        REQUIRE(IsEnabled());
        REQUIRE(RuleCount() == 1);
        const auto* snapshot = Current();
        REQUIRE(snapshot != nullptr);
        REQUIRE(snapshot->SlotMask(kClassShip) == bit(3));
        REQUIRE(snapshot->SlotMask(kClassPlane) == 0);
        REQUIRE(snapshot->SlotMask(-1) == 0);
        const Rule* found = snapshot->Find(kClassShip, 3);
        REQUIRE(found != nullptr);
        REQUIRE((found->effect == kEffectAttackPercent && found->amount == 50 && found->against == kAgainstCity));
        REQUIRE(std::strcmp(found->name, "Name 3") == 0);
        REQUIRE(snapshot->Find(kClassShip, 2) == nullptr);
        REQUIRE(snapshot->Find(kClassPlane, 3) == nullptr);
        REQUIRE(snapshot->Find(kClassShip, 6) == nullptr);
        REQUIRE(snapshot->Find(2, 3) == nullptr);

        REQUIRE(publish(rule("ship-a", kClassShip, 3, kEffectAttackPercent, 50, kAgainstCity)) == 0);
        REQUIRE(RuleCount() == 1);
        REQUIRE(Current() != nullptr);
        REQUIRE(std::strcmp(snapshot->Find(kClassShip, 3)->name, "Name 3") == 0);
    }

    SECTION("a class and slot belongs to one rule")
    {
        REQUIRE(publish(rule("ship-a", kClassShip, 2)) == 0);
        const auto before = RuleCount();
        REQUIRE(publish(rule("ship-b", kClassShip, 2)) == kConflict);
        REQUIRE(publish(rule("other-id", kClassShip, 2, kEffectMovement, 3, kAgainstNone, "other.provider")) == kConflict);
        REQUIRE(publish(rule("ship-a", kClassShip, 2, kEffectMovement, 6)) == kConflict);
        REQUIRE(RuleCount() == before);
        REQUIRE(publish(rule("plane-a", kClassPlane, 2)) == 0);
        REQUIRE(publish(rule("ship-c", kClassShip, 3)) == 0);
        REQUIRE(RuleCount() == 3);
        const Rule twins[] = { rule("x-1", kClassShip, 4), rule("x-2", kClassShip, 4) };
        REQUIRE(publishAll(twins) == kConflict);
        REQUIRE(RuleCount() == 3);
        REQUIRE(Current()->Find(kClassShip, 4) == nullptr);
    }

    SECTION("a replacement removes only the records it owns")
    {
        const Rule owned[] = { rule("ship-a", kClassShip, 0), rule("ship-b", kClassShip, 1) };
        REQUIRE(publishAll(owned) == 0);
        auto lock = AcquirePublicationLock();
        {
            std::vector<Rule> candidate;
            size_t            offset = 0;
            const Rule        next   = rule("ship-c", kClassShip, 0);
            Rule              normalized{};
            REQUIRE(NormalizeRequest(&next, normalized) == 0);
            REQUIRE(BuildCandidate(std::span(&normalized, 1), candidate, offset, nullptr, owned, true) == 0);
            CommitCandidate(candidate);
        }
        lock.unlock();
        REQUIRE(RuleCount() == 1);
        REQUIRE(std::strcmp(Current()->Find(kClassShip, 0)->ruleId, "ship-c") == 0);
        REQUIRE(Current()->Find(kClassShip, 1) == nullptr);

        lock = AcquirePublicationLock();
        std::vector<Rule> candidate;
        size_t            offset     = 0;
        const Rule        retained[] = { rule("ship-c", kClassShip, 0) };
        REQUIRE(BuildCandidate({}, candidate, offset, nullptr, retained, true) == 0);
        CommitCandidate(candidate);
        lock.unlock();
        REQUIRE_FALSE(IsEnabled());
        REQUIRE(Current() == nullptr);
    }

    SECTION("a retained foreign identity is a conflict for a replacement")
    {
        REQUIRE(publish(rule("ship-a", kClassShip, 0)) == 0);
        auto              lock = AcquirePublicationLock();
        std::vector<Rule> candidate;
        size_t            offset = 0;
        const Rule        again  = rule("ship-a", kClassShip, 0);
        REQUIRE(BuildCandidate(std::span(&again, 1), candidate, offset, nullptr, {}, true) == kConflict);
        REQUIRE(offset == 0);
    }

    SECTION("the hooks act only while the rank rule is published too")
    {
        REQUIRE(publish(rule("ship-a", kClassShip, 0)) == 0);
        REQUIRE(Current() != nullptr);
        REQUIRE(Active() == nullptr);
        enableRank();
        REQUIRE(Active() == Current());
    }
}

TEST_CASE("naval_air_upgrade_unit_classes", "[ctest][naval-air-upgrade-rules]")
{
    for (int32_t type = 0; type <= 37; ++type)
    {
        const bool ship  = type >= 19 && type <= 23;
        const bool plane = type == 25 || type == 26;
        INFO("type " << type);
        REQUIRE(ClassOfType(type) == (ship ? kClassShip : plane ? kClassPlane
                                                                : -1));
    }
    REQUIRE(ClassOfType(-1) == -1);
}

TEST_CASE("naval_air_upgrade_decisions", "[ctest][naval-air-upgrade-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    publishFixture();
    enableRank();
    const Snapshot* snapshot = Active();
    REQUIRE(snapshot != nullptr);
    Memory memory;

    SECTION("a class with a published rule passes the flag tests and every other type stays native")
    {
        REQUIRE(UpgradeGateFlags(snapshot, 19, 0x2) == 0);
        REQUIRE(UpgradeGateFlags(snapshot, 23, 0x2) == 0);
        REQUIRE(UpgradeGateFlags(snapshot, 25, 0x4) == 0);
        REQUIRE(UpgradeGateFlags(snapshot, 26, 0x4) == 0);
        REQUIRE(UpgradeGateFlags(snapshot, 27, 0x4) == 0x4);
        REQUIRE(UpgradeGateFlags(snapshot, 4, 0) == 0);
        REQUIRE(UpgradeGateFlags(snapshot, 4, 0x2) == 0x2);
        REQUIRE(UpgradeGateFlags(snapshot, -1, 0x6) == 0x6);
        REQUIRE(UpgradeGateFlags(nullptr, 19, 0x2) == 0x2);
    }

    SECTION("a class with no rule keeps its native flags")
    {
        rerevved::tests::ResetAllRegistries();
        const Rule shipsOnly[] = { rule("ship-a", kClassShip, 0) };
        REQUIRE(publishAll(shipsOnly) == 0);
        enableRank();
        REQUIRE(UpgradeGateFlags(Active(), 19, 0x2) == 0);
        REQUIRE(UpgradeGateFlags(Active(), 25, 0x4) == 0x4);
        memory.unit(1, 3, 25);
        REQUIRE(UnitGateFlags(memory, Active(), Memory::offsetOf(1, 3), 0x4) == 0x4);
        REQUIRE(UnitClassOf(memory, Active(), 1, 3) == -1);
    }

    SECTION("rank for one class leaves the other class's upgrade rules without effect")
    {
        namespace rank = rerevved::naval_air_rank;
        memory.unit(1, 1, 20, bit(9));
        memory.unit(1, 2, 25, bit(10));

        rerevved::tests::ResetAllRegistries();
        REQUIRE(publishAll(std::array{ rule("ship-a", kClassShip, 0), rule("plane-a", kClassPlane, 1) }) == 0);
        REQUIRE(Active() == nullptr);

        enableRank(rank::kClassShip);
        REQUIRE(Active() != nullptr);
        REQUIRE(Active()->SlotMask(kClassShip) == bit(0));
        REQUIRE(Active()->SlotMask(kClassPlane) == 0);
        REQUIRE(Active()->Find(kClassShip, 0) != nullptr);
        REQUIRE(Active()->Find(kClassPlane, 1) == nullptr);
        REQUIRE(UpgradeGateFlags(Active(), 19, 0x2) == 0);
        REQUIRE(UpgradeGateFlags(Active(), 25, 0x4) == 0x4);
        REQUIRE(UnitClassOf(memory, Active(), 1, 1) == kClassShip);
        REQUIRE(UnitClassOf(memory, Active(), 1, 2) == -1);
        REQUIRE(HeldRule(memory, Active(), Memory::offsetOf(1, 1), 9) != nullptr);
        REQUIRE(HeldRule(memory, Active(), Memory::offsetOf(1, 2), 10) == nullptr);
        int32_t index = 0;
        REQUIRE(PickCandidate(memory, Active(), 1, 1, 0, index));
        REQUIRE_FALSE(PickCandidate(memory, Active(), 1, 2, 0, index));

        rerevved::tests::ResetAllRegistries();
        REQUIRE(publishAll(std::array{ rule("ship-a", kClassShip, 0), rule("plane-a", kClassPlane, 1) }) == 0);
        enableRank(rank::kClassPlane);
        REQUIRE(Active() != nullptr);
        REQUIRE(Active()->SlotMask(kClassShip) == 0);
        REQUIRE(Active()->SlotMask(kClassPlane) == bit(1));
        REQUIRE(UpgradeGateFlags(Active(), 19, 0x2) == 0x2);
        REQUIRE(UpgradeGateFlags(Active(), 25, 0x4) == 0);
        REQUIRE(UnitClassOf(memory, Active(), 1, 1) == -1);
        REQUIRE(UnitClassOf(memory, Active(), 1, 2) == kClassPlane);

        rerevved::tests::ResetAllRegistries();
        REQUIRE(publishAll(std::array{ rule("ship-a", kClassShip, 0) }) == 0);
        enableRank(rank::kClassPlane);
        REQUIRE(Active() == nullptr);
    }

    SECTION("the unit record decides the arm flags and bad records fall back")
    {
        memory.unit(2, 7, 21);
        memory.unit(2, 8, 4);
        memory.unit(2, 9, 27);
        memory.unit(2, 10, 21, 0, 5);
        REQUIRE(UnitGateFlags(memory, snapshot, Memory::offsetOf(2, 7), 0x2) == 0);
        REQUIRE(UnitGateFlags(memory, snapshot, Memory::offsetOf(2, 8), 0x2) == 0x2);
        REQUIRE(UnitGateFlags(memory, snapshot, Memory::offsetOf(2, 9), 0x4) == 0x4);
        REQUIRE(UnitGateFlags(memory, snapshot, Memory::offsetOf(2, 10), 0x2) == 0x2);
        REQUIRE(UnitGateFlags(memory, snapshot, Memory::offsetOf(2, 11), 0x2) == 0x2);
        REQUIRE(UnitGateFlags(memory, snapshot, Memory::offsetOf(2, 7) + 1, 0x2) == 0x2);
        REQUIRE(UnitGateFlags(memory, snapshot, 0x54 * 256 * 8, 0x2) == 0x2);
        REQUIRE(UnitGateFlags(memory, nullptr, Memory::offsetOf(2, 7), 0x2) == 0x2);
    }

    SECTION("a unit that holds every published slot is not eligible")
    {
        const uint32_t shipSlots = bit(9) | bit(11) | bit(14);
        memory.unit(0, 1, 20, shipSlots);
        memory.unit(0, 2, 20, shipSlots & ~bit(11));
        memory.unit(0, 3, 20, shipSlots | bit(10) | bit(0));
        memory.unit(0, 4, 20, bit(10) | bit(12));
        memory.unit(0, 5, 25, bit(10));
        memory.unit(0, 6, 25, bit(9) | bit(11));
        memory.unit(0, 7, 4, 0xFFFFFFFF);
        REQUIRE(UpgradesExhausted(memory, snapshot, Memory::offsetOf(0, 1)));
        REQUIRE_FALSE(UpgradesExhausted(memory, snapshot, Memory::offsetOf(0, 2)));
        REQUIRE(UpgradesExhausted(memory, snapshot, Memory::offsetOf(0, 3)));
        REQUIRE_FALSE(UpgradesExhausted(memory, snapshot, Memory::offsetOf(0, 4)));
        REQUIRE(UpgradesExhausted(memory, snapshot, Memory::offsetOf(0, 5)) == true);
        REQUIRE_FALSE(UpgradesExhausted(memory, snapshot, Memory::offsetOf(0, 6)));
        REQUIRE_FALSE(UpgradesExhausted(memory, snapshot, Memory::offsetOf(0, 7)));
        REQUIRE_FALSE(UpgradesExhausted(memory, snapshot, Memory::offsetOf(0, 9)));
        REQUIRE_FALSE(UpgradesExhausted(memory, nullptr, Memory::offsetOf(0, 1)));
    }

    SECTION("the candidate rotation visits every published slot of the unit's class")
    {
        memory.unit(3, 5, 22);
        memory.unit(3, 6, 26);
        memory.unit(3, 7, 4);
        for (int32_t tries = 0; tries < 3; ++tries)
        {
            std::set<int32_t> visited;
            for (int32_t step = 0; step < 3; ++step)
            {
                int32_t index = -1;
                REQUIRE(PickCandidate(memory, snapshot, 3, 5, tries + step, index));
                visited.insert(index);
            }
            REQUIRE(visited == std::set<int32_t>{ 9, 11, 14 });
        }
        // The first try starts at (player + slot) in rotation: 8 mod 3 = 2, the third published slot.
        int32_t index = -1;
        REQUIRE((PickCandidate(memory, snapshot, 3, 5, 0, index) && index == 14));
        REQUIRE((PickCandidate(memory, snapshot, 3, 5, 1, index) && index == 9));
        for (int32_t tries = 0; tries < 4; ++tries)
        {
            REQUIRE((PickCandidate(memory, snapshot, 3, 6, tries, index) && index == 10));
        }
        index = 77;
        REQUIRE_FALSE(PickCandidate(memory, snapshot, 3, 7, 0, index));
        REQUIRE_FALSE(PickCandidate(memory, snapshot, 3, 5, -1, index));
        REQUIRE_FALSE(PickCandidate(memory, snapshot, 3, 200, 0, index));
        REQUIRE_FALSE(PickCandidate(memory, snapshot, 8, 5, 0, index));
        REQUIRE_FALSE(PickCandidate(memory, snapshot, -1, 5, 0, index));
        REQUIRE_FALSE(PickCandidate(memory, snapshot, 3, 256, 0, index));
        REQUIRE_FALSE(PickCandidate(memory, nullptr, 3, 5, 0, index));
        REQUIRE(index == 77);
    }

    SECTION("the list loops visit held published slots above the native nine")
    {
        memory.unit(1, 1, 19, bit(0) | bit(9) | bit(10) | bit(11) | bit(13) | bit(14));
        const uint32_t offset = Memory::offsetOf(1, 1);
        REQUIRE(NextHeldIndex(memory, snapshot, offset, 0) == 9);
        REQUIRE(NextHeldIndex(memory, snapshot, offset, 9) == 9);
        // Slot 1 (bit 10) is not published for ships, and bit 13 is slot 4, also unpublished.
        REQUIRE(NextHeldIndex(memory, snapshot, offset, 10) == 11);
        REQUIRE(NextHeldIndex(memory, snapshot, offset, 12) == 14);
        REQUIRE(NextHeldIndex(memory, snapshot, offset, 15) == -1);
        memory.unit(1, 2, 25, bit(10) | bit(9));
        REQUIRE(NextHeldIndex(memory, snapshot, Memory::offsetOf(1, 2), 9) == 10);
        REQUIRE(NextHeldIndex(memory, snapshot, Memory::offsetOf(1, 2), 11) == -1);
        memory.unit(1, 3, 4, 0xFFFFFFFF);
        REQUIRE(NextHeldIndex(memory, snapshot, Memory::offsetOf(1, 3), 9) == -1);
        REQUIRE(NextHeldIndex(memory, snapshot, Memory::offsetOf(1, 9), 9) == -1);
        REQUIRE(NextHeldIndex(memory, nullptr, offset, 9) == -1);

        const Rule* held = HeldRule(memory, snapshot, offset, 11);
        REQUIRE((held && std::strcmp(held->ruleId, "ship-b") == 0));
        REQUIRE(HeldRule(memory, snapshot, offset, 12) == nullptr);
        REQUIRE(HeldRule(memory, snapshot, offset, 10) == nullptr);
        REQUIRE(HeldRule(memory, snapshot, offset, 8) == nullptr);
        REQUIRE(HeldRule(memory, snapshot, offset, 15) == nullptr);
        REQUIRE(HeldRule(memory, snapshot, Memory::offsetOf(1, 2), 10) != nullptr);
    }

    SECTION("the class state is per thread and cleared after the pass")
    {
        REQUIRE(ShownClass() == -1);
        NoteShownClass(kClassPlane);
        REQUIRE(ShownClass() == kClassPlane);
        ClearShownClass();
        REQUIRE(ShownClass() == -1);
    }
}

TEST_CASE("naval_air_upgrade_text_tokens", "[ctest][naval-air-upgrade-rules]")
{
    const auto parse = [](const char* text)
    {
        return ParseTextToken(text, std::strlen(text));
    };
    REQUIRE(parse("POWERUP") == TextToken::kName);
    REQUIRE(parse("@POWERUP") == TextToken::kName);
    REQUIRE(parse("powerup") == TextToken::kName);
    REQUIRE(parse("POWERUPMONIKER") == TextToken::kMoniker);
    REQUIRE(parse("@PowerUpEffect") == TextToken::kEffect);
    REQUIRE(parse("POWERUPS") == TextToken::kNone);
    REQUIRE(parse("POWER") == TextToken::kNone);
    REQUIRE(parse("@") == TextToken::kNone);
    REQUIRE(parse("") == TextToken::kNone);
    REQUIRE(parse("@@POWERUP") == TextToken::kNone);

    const Rule request = rule("a", kClassShip, 0);
    REQUIRE(std::strcmp(UpgradeText(request, TextToken::kName), "Name 0") == 0);
    REQUIRE(std::strcmp(UpgradeText(request, TextToken::kMoniker), "Moniker 0") == 0);
    REQUIRE(std::strcmp(UpgradeText(request, TextToken::kEffect), "Description 0") == 0);
    REQUIRE(UpgradeText(request, TextToken::kNone) == nullptr);

    constexpr uint32_t keys[] = { 0x82125DB4, 0x82125DBC, 0x82125DCC, 0x82125DD8, 0x82125DE0, 0x82125DEC, 0x82125DF8, 0x82125E00, 0x82125E08 };
    for (int32_t icon = 0; icon < 9; ++icon)
    {
        REQUIRE(IconKeyAddress(icon) == keys[icon]);
    }
    REQUIRE(IconKeyAddress(-1) == 0);
    REQUIRE(IconKeyAddress(kIconPackage) == 0);
}

namespace
{

void publishEffects()
{
    const Rule rules[] = {
        rule("ship-attack-city", kClassShip, 0, kEffectAttackPercent, 50, kAgainstCity),
        rule("ship-attack-ship", kClassShip, 1, kEffectAttackPercent, 20, kAgainstShip),
        rule("ship-attack-air", kClassShip, 2, kEffectAttackPercent, 30, kAgainstAir),
        rule("ship-attack-land", kClassShip, 3, kEffectAttackPercent, 10, kAgainstLand),
        rule("ship-defense-any", kClassShip, 4, kEffectDefensePercent, 25, kAgainstAny),
        rule("ship-support", kClassShip, 5, kEffectNavalSupportPercent, 50),
        rule("plane-move", kClassPlane, 1, kEffectMovement, 3),
        rule("plane-defense-ship", kClassPlane, 2, kEffectDefensePercent, 40, kAgainstShip),
        rule("plane-attack-any", kClassPlane, 3, kEffectAttackPercent, 15, kAgainstAny),
    };
    REQUIRE(publishAll(rules) == 0);
    enableRank();
}

Memory battlefield(uint32_t holderWord, uint8_t holderType, uint8_t opponentType, uint32_t opponentFlags, uint16_t tileFlags)
{
    Memory memory;
    memory.unit(0, 0, holderType, holderWord);
    memory.unit(1, 0, opponentType);
    memory.place(1, 0, 3, 4);
    memory.map(40, 40);
    memory.tile(3, 4, tileFlags);
    memory.definition(opponentType, opponentFlags);
    return memory;
}

} // namespace

TEST_CASE("naval_air_upgrade_card_icon_placement", "[ctest][naval-air-upgrade-rules]")
{
    CardIconPlacement placement{};
    REQUIRE(PlaceCardIcon(0, placement));
    REQUIRE(placement.x == -10.0);
    REQUIRE(placement.y == 36.0);
    REQUIRE(placement.scale == 18.75);
    REQUIRE(PlaceCardIcon(2, placement));
    REQUIRE(placement.x == 36.0);
    REQUIRE(placement.y == 36.0);
    REQUIRE(PlaceCardIcon(3, placement));
    REQUIRE(placement.x == -10.0);
    REQUIRE(placement.y == 12.0);
    REQUIRE(PlaceCardIcon(8, placement));
    REQUIRE(placement.x == 36.0);
    REQUIRE(placement.y == -10.0);
    REQUIRE_FALSE(PlaceCardIcon(9, placement));
}

TEST_CASE("naval_air_upgrade_attack_percent", "[ctest][naval-air-upgrade-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    publishEffects();
    const Snapshot* snapshot = Active();
    const auto      attack   = [&](Memory& memory)
    {
        return CombatPercent(memory, snapshot, kEffectAttackPercent, 0, 0, 1, 0);
    };

    SECTION("each opponent class selects its own rule")
    {
        const uint32_t held = bit(9) | bit(10) | bit(11) | bit(12);
        auto           ship = battlefield(held, 21, 21, 0x2, 0);
        REQUIRE(attack(ship) == 20);
        auto air = battlefield(held, 21, 25, 0x4, 0);
        REQUIRE(attack(air) == 30);
        auto land = battlefield(held, 21, 4, 0, 0);
        REQUIRE(attack(land) == 10);
        auto city = battlefield(held, 21, 4, 0, kTileCity);
        REQUIRE(attack(city) == 60);
        auto port = battlefield(held, 21, 21, 0x2, kTileCity);
        REQUIRE(attack(port) == 70);
    }

    SECTION("a city tile matches during the battle and an unreadable tile does not")
    {
        // The resolver sets 0x8000 on the defender's tile while the battle runs.
        auto fighting = battlefield(bit(9), 21, 4, 0, kTileCity | 0x8000);
        REQUIRE(attack(fighting) == 50);
        auto outside = battlefield(bit(9), 21, 4, 0, kTileCity);
        outside.place(1, 0, 40, 4);
        REQUIRE(attack(outside) == 0);
        auto noMap = battlefield(bit(9), 21, 4, 0, kTileCity);
        noMap.bytes.erase(0x8312A608 + 2 * (40 * 3 + 4));
        REQUIRE(attack(noMap) == 0);
    }

    SECTION("each matching rule adds a combat text line")
    {
        auto        port = battlefield(bit(9) | bit(10) | bit(11) | bit(12), 21, 21, 0x2, kTileCity);
        std::string lines;
        REQUIRE(CombatPercent(port, snapshot, kEffectAttackPercent, 0, 0, 1, 0, &lines) == 70);
        REQUIRE(std::count(lines.begin(), lines.end(), '\n') == 2);
        REQUIRE(lines.find(" +50%\n") != std::string::npos);
        REQUIRE(lines.find(" +20%\n") != std::string::npos);
    }

    SECTION("only held bits of published rules for the holder's class count")
    {
        auto unheld = battlefield(0, 21, 21, 0x2, 0);
        REQUIRE(attack(unheld) == 0);
        auto unpublished = battlefield(bit(9) | bit(10) | bit(13), 25, 21, 0x2, 0);
        REQUIRE(attack(unpublished) == 0);
        auto plane = battlefield(bit(9) | bit(10) | bit(12), 25, 21, 0x2, 0);
        REQUIRE(attack(plane) == 15);
        auto land = battlefield(0xFFFFFFFF, 4, 21, 0x2, 0);
        REQUIRE(attack(land) == 0);
        auto missile = battlefield(0xFFFFFFFF, 27, 21, 0x2, 0);
        REQUIRE(attack(missile) == 0);
    }

    SECTION("the defense effect is not an attack effect and a failed read leaves native")
    {
        auto defense = battlefield(bit(13), 21, 21, 0x2, 0);
        REQUIRE(attack(defense) == 0);
        auto bad = battlefield(bit(10), 21, 21, 0x2, 0);
        REQUIRE(CombatPercent(bad, snapshot, kEffectAttackPercent, 0, 0, 1, 5) == 0);
        REQUIRE(CombatPercent(bad, snapshot, kEffectAttackPercent, 0, 0, 9, 0) == 0);
        REQUIRE(CombatPercent(bad, snapshot, kEffectAttackPercent, 0, 0, 1, -1) == 0);
        REQUIRE(CombatPercent(bad, snapshot, kEffectAttackPercent, 0, 300, 1, 0) == 0);
        REQUIRE(CombatPercent(bad, nullptr, kEffectAttackPercent, 0, 0, 1, 0) == 0);
        REQUIRE(CombatPercent(bad, snapshot, kEffectMovement, 0, 0, 1, 0) == 0);
        bad.definition(21, 0x2);
        bad.bytes.erase(0x82F700D8 + 148 * 21 + 0x50);
        REQUIRE(attack(bad) == 0);
    }

    SECTION("the bonus joins the native percent and stays inside 32 bits")
    {
        REQUIRE(AddCombatPercent(100, 30) == 130);
        REQUIRE(AddCombatPercent(100, 0) == 100);
        REQUIRE(AddCombatPercent(INT32_MAX, 1) == INT32_MAX);
        REQUIRE(AddCombatPercent(INT32_MIN, -1) == INT32_MIN);
        REQUIRE(AddDefenderChoicePercent(0, 50) == 50);
        REQUIRE(AddDefenderChoicePercent(0, -40) == -40);
        REQUIRE(AddDefenderChoicePercent(0, -1000) == -99);
        REQUIRE(AddDefenderChoicePercent(-150, -10) == -150);
        REQUIRE(AddDefenderChoicePercent(-150, 20) == -130);
    }
}

TEST_CASE("naval_air_upgrade_defense_percent", "[ctest][naval-air-upgrade-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    publishEffects();
    const Snapshot* snapshot = Active();
    const auto      defend   = [&](Memory& memory)
    {
        return CombatPercent(memory, snapshot, kEffectDefensePercent, 0, 0, 1, 0);
    };

    SECTION("a ship defender gets its any rule against every attacker")
    {
        auto land = battlefield(bit(13), 21, 4, 0, 0);
        REQUIRE(defend(land) == 25);
        auto air = battlefield(bit(13), 21, 25, 0x4, kTileCity);
        REQUIRE(defend(air) == 25);
    }

    SECTION("a plane defender needs a ship attacker for its ship rule")
    {
        auto ship = battlefield(bit(11), 25, 21, 0x2, 0);
        REQUIRE(defend(ship) == 40);
        auto land = battlefield(bit(11), 25, 4, 0, 0);
        REQUIRE(defend(land) == 0);
        auto unheld = battlefield(bit(10), 25, 21, 0x2, 0);
        REQUIRE(defend(unheld) == 0);
    }

    SECTION("a city target is never matched for a defender")
    {
        REQUIRE_FALSE(AgainstMatches(kAgainstCity, 0x2, 0));
        REQUIRE(AgainstMatches(kAgainstCity, 0, kTileCity));
        REQUIRE_FALSE(AgainstMatches(kAgainstNone, 0x2, kTileCity));
        REQUIRE(AgainstMatches(kAgainstLand, 0, kTileCity));
        REQUIRE_FALSE(AgainstMatches(kAgainstLand, 0x6, 0));
    }

    SECTION("several matching rules add")
    {
        rerevved::tests::ResetAllRegistries();
        const Rule rules[] = { rule("a", kClassShip, 0, kEffectDefensePercent, 25, kAgainstAny), rule("b", kClassShip, 1, kEffectDefensePercent, 15, kAgainstShip), rule("c", kClassShip, 2, kEffectDefensePercent, -5, kAgainstLand) };
        REQUIRE(publishAll(rules) == 0);
        enableRank();
        auto ship = battlefield(bit(9) | bit(10) | bit(11), 21, 21, 0x2, 0);
        REQUIRE(CombatPercent(ship, Active(), kEffectDefensePercent, 0, 0, 1, 0) == 40);
        auto land = battlefield(bit(9) | bit(10) | bit(11), 21, 4, 0, 0);
        REQUIRE(CombatPercent(land, Active(), kEffectDefensePercent, 0, 0, 1, 0) == 20);
    }
}

TEST_CASE("naval_air_upgrade_movement", "[ctest][naval-air-upgrade-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    const Rule                                 rules[] = { rule("ship-a", kClassShip, 0, kEffectMovement, 3), rule("ship-b", kClassShip, 1, kEffectMovement, 6), rule("ship-c", kClassShip, 2, kEffectAttackPercent, 10, kAgainstAny), rule("plane-a", kClassPlane, 0, kEffectMovement, -5) };
    REQUIRE(publishAll(rules) == 0);
    enableRank();
    const Snapshot* snapshot = Active();
    Memory          memory;
    memory.unit(0, 1, 21, bit(9) | bit(10) | bit(11) | bit(12));
    memory.movement(0, 1, 9);

    SECTION("the grant adds only the granted slot and the refill adds every held slot")
    {
        REQUIRE(MovementBonus(memory, snapshot, Memory::offsetOf(0, 1), 10) == 6);
        REQUIRE(MovementBonus(memory, snapshot, Memory::offsetOf(0, 1), 11) == 0);
        REQUIRE(MovementBonus(memory, snapshot, Memory::offsetOf(0, 1), 13) == 0);
        REQUIRE(MovementBonus(memory, snapshot, Memory::offsetOf(0, 1), -1) == 9);
        REQUIRE(ApplyMovementBonus(memory, snapshot, Memory::offsetOf(0, 1), 10));
        REQUIRE(memory.movement(0, 1) == 15);
        REQUIRE(ApplyMovementBonus(memory, snapshot, Memory::offsetOf(0, 1), -1));
        REQUIRE(memory.movement(0, 1) == 24);
    }

    SECTION("a unit with no movement rule is left alone")
    {
        memory.unit(0, 2, 21, bit(11) | bit(13));
        memory.movement(0, 2, 9);
        REQUIRE_FALSE(ApplyMovementBonus(memory, snapshot, Memory::offsetOf(0, 2), -1));
        REQUIRE(memory.movement(0, 2) == 9);
        memory.unit(0, 3, 4, 0xFFFFFFFF);
        memory.movement(0, 3, 9);
        REQUIRE_FALSE(ApplyMovementBonus(memory, snapshot, Memory::offsetOf(0, 3), -1));
        REQUIRE(memory.movement(0, 3) == 9);
        REQUIRE_FALSE(ApplyMovementBonus(memory, nullptr, Memory::offsetOf(0, 1), -1));
        REQUIRE_FALSE(ApplyMovementBonus(memory, snapshot, Memory::offsetOf(0, 9), -1));
        REQUIRE(memory.movement(0, 1) == 9);
    }

    SECTION("the byte stays inside 0 to 127 and a plane uses its own class rule")
    {
        REQUIRE(AddMovement(120, 9) == 127);
        REQUIRE(AddMovement(127, 3) == 127);
        REQUIRE(AddMovement(3, -5) == 0);
        REQUIRE(AddMovement(10, 0) == 10);
        // A byte already above the signed range is not lowered.
        REQUIRE(AddMovement(200, 3) == 200);
        REQUIRE(AddMovement(200, -3) == 200);
        memory.unit(1, 4, 25, bit(9));
        memory.movement(1, 4, 12);
        REQUIRE(ApplyMovementBonus(memory, snapshot, Memory::offsetOf(1, 4), 9));
        REQUIRE(memory.movement(1, 4) == 7);
        memory.movement(0, 1, 125);
        REQUIRE(ApplyMovementBonus(memory, snapshot, Memory::offsetOf(0, 1), -1));
        REQUIRE(memory.movement(0, 1) == 127);
    }
}

TEST_CASE("naval_air_upgrade_support_percent", "[ctest][naval-air-upgrade-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    publishEffects();
    const Snapshot* snapshot = Active();
    Memory          memory;
    memory.unit(2, 5, 22, bit(14));
    memory.unit(2, 6, 22, bit(14) | bit(9));
    memory.unit(2, 7, 22, bit(9));
    memory.unit(2, 8, 25, bit(14));

    SECTION("a supporting ship that holds the bit scales its numerator")
    {
        REQUIRE(SupportNumerator(memory, snapshot, 2, 5, 40) == 60);
        REQUIRE(SupportNumerator(memory, snapshot, 2, 6, 40) == 60);
        REQUIRE(SupportNumerator(memory, snapshot, 2, 5, 7) == 10);
    }

    SECTION("everything else keeps the native numerator")
    {
        REQUIRE(SupportNumerator(memory, snapshot, 2, 7, 40) == 40);
        REQUIRE(SupportNumerator(memory, snapshot, 2, 8, 40) == 40);
        REQUIRE(SupportNumerator(memory, snapshot, 2, 9, 40) == 40);
        REQUIRE(SupportNumerator(memory, snapshot, 9, 5, 40) == 40);
        REQUIRE(SupportNumerator(memory, nullptr, 2, 5, 40) == 40);
    }

    SECTION("several rules add, a large cut stops at zero and the product stays inside 32 bits")
    {
        rerevved::tests::ResetAllRegistries();
        const Rule rules[] = { rule("a", kClassShip, 0, kEffectNavalSupportPercent, 50), rule("b", kClassShip, 1, kEffectNavalSupportPercent, 100), rule("c", kClassShip, 2, kEffectNavalSupportPercent, -1000) };
        REQUIRE(publishAll(rules) == 0);
        enableRank();
        memory.unit(3, 1, 20, bit(9) | bit(10));
        memory.unit(3, 2, 20, bit(11));
        REQUIRE(SupportNumerator(memory, Active(), 3, 1, 40) == 100);
        REQUIRE(SupportNumerator(memory, Active(), 3, 2, 40) == 0);
        REQUIRE(SupportNumerator(memory, Active(), 3, 1, INT32_MAX) == INT32_MAX);
    }
}

namespace
{

constexpr uint32_t kRecordBase = 0x830F2BF0;
constexpr uint32_t kTerrain    = 0x8312B288;

void publishCapture(std::initializer_list<int32_t> amounts)
{
    rerevved::tests::ResetAllRegistries();
    std::vector<Rule> rules;
    int32_t           slot = 0;
    for (const int32_t amount : amounts)
    {
        rules.push_back(rule(("capture-" + std::to_string(slot)).c_str(), kClassShip, slot, kEffectCapturePercent, amount));
        ++slot;
    }
    rules.push_back(rule("ship-attack", kClassShip, 5, kEffectAttackPercent, 10, kAgainstAny));
    REQUIRE(publishAll(rules) == 0);
    enableRank();
}

// Player 0 ship 3 at (5, 6) attacks player 1 ship 7 at (3, 4) over open sea.
Memory seaBattle(uint32_t attackerWord, uint8_t attackerType = 21)
{
    Memory memory;
    memory.unit(0, 3, attackerType, attackerWord);
    memory.place(0, 3, 5, 6);
    memory.unit(1, 7, 22);
    memory.place(1, 7, 3, 4);
    memory.map(40, 40);
    memory.definition(22, 0x2);
    memory.tile(3, 4, 0x8000);
    memory.put(kTerrain + 40 * 3 + 4, 0, 1);
    memory.put(kTurnWord, 12, 4);
    return memory;
}

void retire(Memory& memory, uint32_t player, uint32_t slot)
{
    memory.put(kRecordBase + Memory::offsetOf(player, slot) + 0x0C, 0x80000000, 4);
}

CaptureClaim seaClaim()
{
    return { 0, 3, 21, 1, 7, 22 };
}

uint32_t turnWithRoll(uint32_t roll)
{
    for (uint32_t turn = 0; turn < 100000; ++turn)
    {
        if (CaptureRoll(turn, seaClaim(), 3, 4) == roll)
        {
            return turn;
        }
    }
    FAIL("no turn rolls " << roll);
    return 0;
}

} // namespace

TEST_CASE("naval_air_upgrade_capture_percent", "[ctest][naval-air-upgrade-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;

    SECTION("held capture rules add and stop at 100")
    {
        publishCapture({ 60, 70, 30 });
        const auto* snapshot = Active();
        Memory      memory;
        memory.unit(2, 1, 21, bit(9));
        memory.unit(2, 2, 21, bit(9) | bit(10));
        memory.unit(2, 3, 21, bit(11));
        memory.unit(2, 4, 21, bit(14));
        memory.unit(2, 5, 21, bit(12));
        memory.unit(2, 6, 25, bit(9));
        memory.unit(2, 7, 4, bit(9));
        REQUIRE(CapturePercent(memory, snapshot, 2, 1) == 60);
        REQUIRE(CapturePercent(memory, snapshot, 2, 2) == 100);
        REQUIRE(CapturePercent(memory, snapshot, 2, 3) == 30);
        REQUIRE(CapturePercent(memory, snapshot, 2, 4) == 0);
        REQUIRE(CapturePercent(memory, snapshot, 2, 5) == 0);
        REQUIRE(CapturePercent(memory, snapshot, 2, 6) == 0);
        REQUIRE(CapturePercent(memory, snapshot, 2, 7) == 0);
        REQUIRE(CapturePercent(memory, snapshot, 2, 9) == 0);
        REQUIRE(CapturePercent(memory, snapshot, 9, 1) == 0);
        REQUIRE(CapturePercent(memory, nullptr, 2, 1) == 0);
    }

    SECTION("the roll is deterministic, bounded and depends on every input")
    {
        const CaptureClaim base = seaClaim();
        const uint32_t     roll = CaptureRoll(12, base, 3, 4);
        REQUIRE(CaptureRoll(12, base, 3, 4) == roll);
        std::set<uint32_t> seen;
        for (uint32_t turn = 0; turn < 3000; ++turn)
        {
            const uint32_t value = CaptureRoll(turn, base, 3, 4);
            REQUIRE(value < 100);
            seen.insert(value);
        }
        REQUIRE(seen.size() >= 95);
        std::set<uint32_t> varied;
        for (int field = 0; field < 7; ++field)
        {
            CaptureClaim claim = base;
            uint32_t     turn  = 12;
            int32_t      x     = 3;
            int32_t      y     = 4;
            for (int step = 1; step <= 8; ++step)
            {
                switch (field)
                {
                    case 0:
                        turn = 12 + step;
                        break;
                    case 1:
                        claim.attackerPlayer = base.attackerPlayer + step;
                        break;
                    case 2:
                        claim.attackerSlot = base.attackerSlot + step;
                        break;
                    case 3:
                        claim.defenderPlayer = base.defenderPlayer + step;
                        break;
                    case 4:
                        claim.defenderSlot = base.defenderSlot + step;
                        break;
                    case 5:
                        x = 3 + step;
                        break;
                    default:
                        y = 4 + step;
                        break;
                }
                if (CaptureRoll(turn, claim, x, y) != roll)
                {
                    varied.insert(static_cast<uint32_t>(field));
                    break;
                }
            }
        }
        REQUIRE(varied.size() == 7);
    }

    SECTION("the roll must be below the percent")
    {
        const auto decide = [](int32_t amount, uint32_t roll)
        {
            publishCapture({ amount });
            auto memory = seaBattle(bit(9));
            memory.put(kTurnWord, turnWithRoll(roll), 4);
            CaptureClaim claim{};
            return DecideCapture(memory, Active(), 0, 3, 1, 7, claim);
        };
        REQUIRE(decide(1, 0));
        REQUIRE_FALSE(decide(1, 1));
        REQUIRE(decide(50, 49));
        REQUIRE_FALSE(decide(50, 50));
        REQUIRE(decide(100, 99));
        REQUIRE(decide(100, 0));
    }

    SECTION("summed rules decide the threshold and a sum past 100 always wins")
    {
        publishCapture({ 30, 40 });
        auto memory = seaBattle(bit(9) | bit(10));
        memory.put(kTurnWord, turnWithRoll(69), 4);
        CaptureClaim claim{};
        REQUIRE(DecideCapture(memory, Active(), 0, 3, 1, 7, claim));
        memory.put(kTurnWord, turnWithRoll(70), 4);
        REQUIRE_FALSE(DecideCapture(memory, Active(), 0, 3, 1, 7, claim));
        publishCapture({ 80, 90 });
        auto capped = seaBattle(bit(9) | bit(10));
        capped.put(kTurnWord, turnWithRoll(99), 4);
        REQUIRE(DecideCapture(capped, Active(), 0, 3, 1, 7, claim));
    }

    SECTION("a passing roll records what the kill is about to retire")
    {
        publishCapture({ 100 });
        auto         memory = seaBattle(bit(9));
        CaptureClaim claim{};
        REQUIRE(DecideCapture(memory, Active(), 0, 3, 1, 7, claim));
        REQUIRE(claim.attackerPlayer == 0);
        REQUIRE(claim.attackerSlot == 3);
        REQUIRE(claim.attackerType == 21);
        REQUIRE(claim.defenderPlayer == 1);
        REQUIRE(claim.defenderSlot == 7);
        REQUIRE(claim.defenderType == 22);
    }

    SECTION("every other condition keeps the defender dead and nothing more")
    {
        publishCapture({ 100 });
        const auto*  snapshot = Active();
        CaptureClaim claim{};
        const auto   rejected = [&](Memory& memory, int32_t defenderPlayer = 1, int32_t defenderSlot = 7)
        {
            return !DecideCapture(memory, snapshot, 0, 3, defenderPlayer, defenderSlot, claim);
        };
        auto baseline = seaBattle(bit(9));
        REQUIRE_FALSE(rejected(baseline));

        auto unheld = seaBattle(bit(10));
        REQUIRE(rejected(unheld));
        auto otherEffect = seaBattle(bit(13));
        REQUIRE(rejected(otherEffect));
        auto land = seaBattle(bit(9), 4);
        REQUIRE(rejected(land));
        auto plane = seaBattle(bit(9), 25);
        REQUIRE(rejected(plane));
        auto landDefender = seaBattle(bit(9));
        landDefender.definition(22, 0);
        REQUIRE(rejected(landDefender));
        auto airDefender = seaBattle(bit(9));
        airDefender.definition(22, 0x4);
        REQUIRE(rejected(airDefender));
        auto coast = seaBattle(bit(9));
        coast.put(kTerrain + 40 * 3 + 4, 1, 1);
        REQUIRE(rejected(coast));
        auto port = seaBattle(bit(9));
        port.tile(3, 4, kTileCity | 0x8000);
        REQUIRE(rejected(port));
        auto noTerrain = seaBattle(bit(9));
        noTerrain.bytes.erase(kTerrain + 40 * 3 + 4);
        REQUIRE(rejected(noTerrain));
        auto noTile = seaBattle(bit(9));
        noTile.bytes.erase(0x8312A608 + 2 * (40 * 3 + 4));
        REQUIRE(rejected(noTile));
        auto noTurn = seaBattle(bit(9));
        noTurn.bytes.erase(kTurnWord);
        REQUIRE(rejected(noTurn));
        auto outside = seaBattle(bit(9));
        outside.place(1, 7, 40, 4);
        REQUIRE(rejected(outside));
        auto ownShip = seaBattle(bit(9));
        ownShip.unit(0, 8, 22);
        ownShip.place(0, 8, 3, 4);
        REQUIRE(rejected(ownShip, 0, 8));
        auto badPlayer = seaBattle(bit(9));
        REQUIRE(rejected(badPlayer, 8, 7));
        REQUIRE(rejected(badPlayer, -1, 7));
        REQUIRE(rejected(badPlayer, 1, 256));
        auto stranger = seaBattle(bit(9));
        stranger.unit(1, 7, 22, 0, 5);
        REQUIRE(rejected(stranger));
        auto badAttacker = seaBattle(bit(9));
        badAttacker.unit(0, 3, 21, bit(9), 5);
        REQUIRE(rejected(badAttacker));
    }

    SECTION("without the rank rule or a published capture rule nothing is claimed")
    {
        publishCapture({ 100 });
        auto         memory = seaBattle(bit(9));
        CaptureClaim claim{};
        REQUIRE_FALSE(DecideCapture(memory, nullptr, 0, 3, 1, 7, claim));
        rerevved::tests::ResetAllRegistries();
        REQUIRE(publish(rule("ship-attack", kClassShip, 0, kEffectAttackPercent, 10, kAgainstAny)) == 0);
        enableRank();
        REQUIRE_FALSE(DecideCapture(memory, Active(), 0, 3, 1, 7, claim));
    }
}

TEST_CASE("naval_air_upgrade_capture_claim", "[ctest][naval-air-upgrade-rules]")
{
    const CaptureClaim claim = seaClaim();
    int32_t            x     = 0;
    int32_t            y     = 0;

    SECTION("a live attacker and a retired defender give the attacker's tile")
    {
        auto memory = seaBattle(bit(9));
        retire(memory, 1, 7);
        REQUIRE(ClaimStands(memory, claim, x, y));
        REQUIRE(x == 5);
        REQUIRE(y == 6);
    }

    SECTION("a retired attacker, a live defender or a changed attacker withdraw the claim")
    {
        auto bothDead = seaBattle(bit(9));
        retire(bothDead, 1, 7);
        retire(bothDead, 0, 3);
        REQUIRE_FALSE(ClaimStands(bothDead, claim, x, y));
        auto defenderLives = seaBattle(bit(9));
        REQUIRE_FALSE(ClaimStands(defenderLives, claim, x, y));
        auto retyped = seaBattle(bit(9), 22);
        retire(retyped, 1, 7);
        REQUIRE_FALSE(ClaimStands(retyped, claim, x, y));
        auto notShip = seaBattle(bit(9), 4);
        retire(notShip, 1, 7);
        CaptureClaim land = claim;
        land.attackerType = 4;
        REQUIRE_FALSE(ClaimStands(notShip, land, x, y));
        auto replaced = seaBattle(bit(9));
        retire(replaced, 1, 7);
        replaced.unit(0, 3, 21, bit(9), 4);
        REQUIRE_FALSE(ClaimStands(replaced, claim, x, y));
        auto badSlot = seaBattle(bit(9));
        retire(badSlot, 1, 7);
        CaptureClaim outOfRange = claim;
        outOfRange.defenderSlot = 256;
        REQUIRE_FALSE(ClaimStands(badSlot, outOfRange, x, y));
    }
}

TEST_CASE("naval_air_upgrade_created_unit", "[ctest][naval-air-upgrade-rules]")
{
    constexpr uint32_t object = 0x40001000;
    Memory             memory;
    memory.unit(0, 9, 22);
    memory.place(0, 9, 5, 6);
    const uint32_t record = kRecordBase + Memory::offsetOf(0, 9);
    memory.put(record + 0x30, 9, 2);
    memory.put(record + 0x3C, object, 4);
    memory.put(object + 0x84, record, 4);

    SECTION("owner, type, slot, tile and back pointer agree")
    {
        REQUIRE(CreatedUnitMatches(memory, 0, 22, 9, 5, 6));
        auto zeroSlot = memory;
        zeroSlot.unit(0, 0, 22);
        zeroSlot.place(0, 0, 5, 6);
        zeroSlot.put(kRecordBase + Memory::offsetOf(0, 0) + 0x3C, object, 4);
        zeroSlot.put(object + 0x84, kRecordBase + Memory::offsetOf(0, 0), 4);
        REQUIRE(CreatedUnitMatches(zeroSlot, 0, 22, 0, 5, 6));
    }

    SECTION("any disagreement or unreadable word fails")
    {
        REQUIRE_FALSE(CreatedUnitMatches(memory, 1, 22, 9, 5, 6));
        REQUIRE_FALSE(CreatedUnitMatches(memory, 0, 21, 9, 5, 6));
        REQUIRE_FALSE(CreatedUnitMatches(memory, 0, 22, 8, 5, 6));
        REQUIRE_FALSE(CreatedUnitMatches(memory, 0, 22, 9, 4, 6));
        REQUIRE_FALSE(CreatedUnitMatches(memory, 0, 22, 9, 5, 7));
        REQUIRE_FALSE(CreatedUnitMatches(memory, 0, 22, 256, 5, 6));
        REQUIRE_FALSE(CreatedUnitMatches(memory, 8, 22, 9, 5, 6));
        auto wrongOwner = memory;
        wrongOwner.unit(0, 9, 22, 0, 3);
        REQUIRE_FALSE(CreatedUnitMatches(wrongOwner, 0, 22, 9, 5, 6));
        auto wrongSlot = memory;
        wrongSlot.put(record + 0x30, 8, 2);
        REQUIRE_FALSE(CreatedUnitMatches(wrongSlot, 0, 22, 9, 5, 6));
        auto stale = memory;
        stale.put(object + 0x84, record + 0x54, 4);
        REQUIRE_FALSE(CreatedUnitMatches(stale, 0, 22, 9, 5, 6));
        auto noObject = memory;
        noObject.put(record + 0x3C, 0, 4);
        REQUIRE_FALSE(CreatedUnitMatches(noObject, 0, 22, 9, 5, 6));
        auto unreadable = memory;
        unreadable.bytes.erase(object + 0x84);
        REQUIRE_FALSE(CreatedUnitMatches(unreadable, 0, 22, 9, 5, 6));
    }
}

TEST_CASE("naval_air_upgrade_unit_index", "[ctest][naval-air-upgrade-rules]")
{
    int32_t player = -1;
    int32_t slot   = -1;
    REQUIRE(UnitIndex(Memory::offsetOf(0, 0), player, slot));
    REQUIRE((player == 0 && slot == 0));
    REQUIRE(UnitIndex(Memory::offsetOf(7, 255), player, slot));
    REQUIRE((player == 7 && slot == 255));
    REQUIRE(UnitIndex(Memory::offsetOf(3, 17), player, slot));
    REQUIRE((player == 3 && slot == 17));
    REQUIRE_FALSE(UnitIndex(Memory::offsetOf(8, 0), player, slot));
    REQUIRE_FALSE(UnitIndex(Memory::offsetOf(1, 1) + 1, player, slot));
}

namespace
{

struct PromptRun
{
    std::vector<int32_t> offered;
    int32_t              iterations = 0;
};

PromptRun runPrompt(Memory& memory, const Snapshot* snapshot, int32_t player, int32_t slot, uint32_t word)
{
    PromptRun run;
    uint32_t  held  = word;
    int32_t   tries = 0;
    while (true)
    {
        ++run.iterations;
        if (NothingLeftToOffer(memory, snapshot, player, slot, held))
        {
            tries = kPromptTryLimit;
        }
        int32_t index = 0;
        REQUIRE(PickCandidate(memory, snapshot, player, slot, tries, index));
        if (!(held & bit(index)))
        {
            run.offered.push_back(index);
            held |= bit(index);
        }
        ++tries;
        if (tries > kPromptTryLimit || run.offered.size() == 2)
        {
            return run;
        }
    }
}

} // namespace

TEST_CASE("naval_air_upgrade_prompt_rows", "[ctest][naval-air-upgrade-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    publishFixture();
    enableRank();
    const Snapshot* snapshot = Active();
    Memory          memory;

    SECTION("one unheld slot is offered once and the loop ends early")
    {
        memory.unit(0, 1, 21, bit(9) | bit(11) | bit(3));
        const auto run = runPrompt(memory, snapshot, 0, 1, bit(9) | bit(11) | bit(3));
        REQUIRE(run.offered == std::vector<int32_t>{ 14 });
        REQUIRE(run.iterations <= 5);
    }

    SECTION("two unheld slots are both offered")
    {
        memory.unit(0, 1, 21, bit(9));
        const auto run = runPrompt(memory, snapshot, 0, 1, bit(9));
        REQUIRE(run.offered.size() == 2);
        REQUIRE(std::set<int32_t>(run.offered.begin(), run.offered.end()) == std::set<int32_t>{ 11, 14 });
        REQUIRE(run.iterations <= 5);
    }

    SECTION("three unheld slots show two rows")
    {
        memory.unit(0, 1, 21, 0);
        const auto run = runPrompt(memory, snapshot, 0, 1, 0);
        REQUIRE(run.offered.size() == 2);
        REQUIRE(run.offered[0] != run.offered[1]);
    }

    SECTION("nothing is left to offer only when the class is covered")
    {
        memory.unit(0, 1, 21, 0);
        REQUIRE_FALSE(NothingLeftToOffer(memory, snapshot, 0, 1, bit(9) | bit(11)));
        REQUIRE(NothingLeftToOffer(memory, snapshot, 0, 1, bit(9) | bit(11) | bit(14)));
        REQUIRE_FALSE(NothingLeftToOffer(memory, snapshot, 0, 5, 0xFFFFFFFF));
        REQUIRE_FALSE(NothingLeftToOffer(memory, nullptr, 0, 1, 0xFFFFFFFF));
        memory.unit(0, 2, 4, 0);
        REQUIRE_FALSE(NothingLeftToOffer(memory, snapshot, 0, 2, 0xFFFFFFFF));
    }
}

TEST_CASE("naval_air_upgrade_defender_choice", "[ctest][naval-air-upgrade-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    publishEffects();
    const Snapshot* snapshot = Active();
    Memory          memory;
    memory.unit(0, 0, 25, bit(11));
    memory.unit(0, 1, 21, bit(13));
    memory.definition(21, 0x2);
    memory.definition(4, 0);

    SECTION("a known attacker type selects the class rule")
    {
        REQUIRE(DefensePercentAgainstType(memory, snapshot, 0, 0, 21) == 40);
        REQUIRE(DefensePercentAgainstType(memory, snapshot, 0, 0, 4) == 0);
        REQUIRE(DefensePercentAgainstType(memory, snapshot, 0, 1, 4) == 25);
    }

    SECTION("an unknown attacker counts the any rules only")
    {
        REQUIRE(DefensePercentAgainstType(memory, snapshot, 0, 0, -1) == 0);
        REQUIRE(DefensePercentAgainstType(memory, snapshot, 0, 0, 99) == 0);
        REQUIRE(DefensePercentAgainstType(memory, snapshot, 0, 1, -1) == 25);
    }

    SECTION("bad holders and no snapshot stay native")
    {
        REQUIRE(DefensePercentAgainstType(memory, snapshot, 0, 9, 21) == 0);
        REQUIRE(DefensePercentAgainstType(memory, snapshot, 9, 0, 21) == 0);
        REQUIRE(DefensePercentAgainstType(memory, nullptr, 0, 0, 21) == 0);
        memory.unit(0, 2, 4, 0xFFFFFFFF);
        REQUIRE(DefensePercentAgainstType(memory, snapshot, 0, 2, 21) == 0);
    }
}

TEST_CASE("naval_air_upgrade_automatic_slot", "[ctest][naval-air-upgrade-rules]")
{
    constexpr uint32_t published = 0b100101;

    SECTION("only an unheld published slot comes back")
    {
        for (uint32_t turn = 0; turn < 64; ++turn)
        {
            for (const uint32_t held : { 0u, bit(9), bit(11) | bit(3), bit(9) | bit(14) })
            {
                const int32_t picked = AutomaticUpgradeSlot(published, held, turn, 1, 7);
                REQUIRE(picked >= 0);
                REQUIRE((published & (1u << picked)) != 0);
                REQUIRE((held & bit(kFirstIndex + picked)) == 0);
            }
        }
    }

    SECTION("the same inputs give the same slot and the inputs spread it")
    {
        REQUIRE(AutomaticUpgradeSlot(published, 0, 12, 2, 5) == AutomaticUpgradeSlot(published, 0, 12, 2, 5));
        std::set<int32_t> byTurn;
        std::set<int32_t> byPlayer;
        std::set<int32_t> bySlot;
        for (uint32_t index = 0; index < 32; ++index)
        {
            byTurn.insert(AutomaticUpgradeSlot(published, 0, index, 2, 5));
            byPlayer.insert(AutomaticUpgradeSlot(published, 0, 12, static_cast<int32_t>(index % 8), 5));
            bySlot.insert(AutomaticUpgradeSlot(published, 0, 12, 2, static_cast<int32_t>(index)));
        }
        REQUIRE(byTurn == std::set<int32_t>{ 0, 2, 5 });
        REQUIRE(byPlayer.size() > 1);
        REQUIRE(bySlot.size() > 1);
    }

    SECTION("a fully held or unpublished class has no slot")
    {
        REQUIRE(AutomaticUpgradeSlot(published, bit(9) | bit(11) | bit(14), 3, 0, 0) == -1);
        REQUIRE(AutomaticUpgradeSlot(0, 0, 3, 0, 0) == -1);
        REQUIRE(AutomaticUpgradeSlot(published, 0xFFFFFFFF, 3, 0, 0) == -1);
    }
}

TEST_CASE("naval_air_upgrade_automatic_grant", "[ctest][naval-air-upgrade-rules]")
{
    const rerevved::tests::ScopedRegistryReset registryScope;
    publishFixture();
    enableRank();
    const Snapshot*    snapshot = Active();
    Memory             memory;
    constexpr uint32_t humans = 0b001;
    constexpr uint32_t turn   = 41;

    SECTION("an Elite ship of an AI player takes one unheld published slot like the native grant")
    {
        memory.unit(2, 9, 21, bit(14) | bit(3));
        memory.rank(2, 9, 3);
        memory.movement(2, 9, 10);
        const int32_t index = GrantAutomaticUpgrade(memory, snapshot, Memory::offsetOf(2, 9), humans, turn);
        REQUIRE((index == 9 || index == 11));
        REQUIRE(memory.rank(2, 9) == 2);
        REQUIRE(memory.word(2, 9) == (bit(14) | bit(3) | bit(index)));
        REQUIRE(memory.movement(2, 9) == 13);
        REQUIRE(GrantAutomaticUpgrade(memory, snapshot, Memory::offsetOf(2, 9), humans, turn) == -1);
        REQUIRE(memory.rank(2, 9) == 2);
    }

    SECTION("an Elite plane takes its own class slot")
    {
        memory.unit(3, 1, 26, 0);
        memory.rank(3, 1, 3);
        REQUIRE(GrantAutomaticUpgrade(memory, snapshot, Memory::offsetOf(3, 1), humans, turn) == 10);
        REQUIRE(memory.word(3, 1) == bit(10));
    }

    SECTION("a human player, a land unit, a lower rank and a full unit stay as they were")
    {
        memory.unit(0, 4, 21, 0);
        memory.rank(0, 4, 3);
        memory.unit(2, 4, 4, 0);
        memory.rank(2, 4, 3);
        memory.unit(2, 5, 21, 0);
        memory.rank(2, 5, 2);
        memory.unit(2, 6, 21, bit(9) | bit(11) | bit(14));
        memory.rank(2, 6, 3);
        REQUIRE(GrantAutomaticUpgrade(memory, snapshot, Memory::offsetOf(0, 4), humans, turn) == -1);
        REQUIRE(GrantAutomaticUpgrade(memory, snapshot, Memory::offsetOf(2, 4), humans, turn) == -1);
        REQUIRE(GrantAutomaticUpgrade(memory, snapshot, Memory::offsetOf(2, 5), humans, turn) == -1);
        REQUIRE(GrantAutomaticUpgrade(memory, snapshot, Memory::offsetOf(2, 6), humans, turn) == -1);
        REQUIRE(GrantAutomaticUpgrade(memory, nullptr, Memory::offsetOf(2, 5), humans, turn) == -1);
        REQUIRE(GrantAutomaticUpgrade(memory, snapshot, Memory::offsetOf(8, 0), humans, turn) == -1);
        REQUIRE(memory.rank(0, 4) == 3);
        REQUIRE(memory.word(0, 4) == 0);
        REQUIRE(memory.rank(2, 4) == 3);
        REQUIRE(memory.word(2, 4) == 0);
        REQUIRE(memory.rank(2, 5) == 2);
        REQUIRE(memory.word(2, 5) == 0);
        REQUIRE(memory.rank(2, 6) == 3);
        REQUIRE(memory.word(2, 6) == (bit(9) | bit(11) | bit(14)));
    }
}
