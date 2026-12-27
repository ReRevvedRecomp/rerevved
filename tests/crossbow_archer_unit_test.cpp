#include "crossbow_archer_unit.h"

#include "registry_scope.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <vector>

using namespace rerevved::crossbow_archer_unit;

namespace
{

Rule request(const char* ruleId, int32_t attack, int32_t defense, int32_t production)
{
    Rule rule{};
    rule.structSize = sizeof(rule);
    std::strcpy(rule.providerId, "test.crossbow");
    std::strcpy(rule.ruleId, ruleId);
    rule.attack     = attack;
    rule.defense    = defense;
    rule.production = production;
    return rule;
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

// The retail Archer record: name and art token "Archer", Bronze Working, hidden by 15.
Record archerRecord()
{
    Record record{};
    std::memcpy(record.data(), "Archer", 6);
    std::memcpy(record.data() + 0x20, "Archer", 6);
    const uint8_t strength[] = { 0x01, 0x02, 0x01, 0x00, 0x02, 0xFF, 0x02, 0x06, 0x07, 0x00, 0x00, 0x02, 0x00, 0x0F, 0x00, 0x18, 0x00, 0x04, 0x05, 0x28 };
    std::memcpy(record.data() + 0x40, strength, sizeof(strength));
    std::memcpy(record.data() + 0x54, "Phalanx", 7);
    std::memcpy(record.data() + 0x74, "Phalanx", 7);
    return record;
}

class FakeMemory final : public Memory
{
public:
    explicit FakeMemory(const Record& archer)
    {
        bytes.resize(kRecordAddress + kDefinitionStride + 0x100 - kDefinitionTable);
        std::memcpy(&bytes[kArcherAddress - kDefinitionTable], archer.data(), archer.size());
        // Text that record 38 overwrites.
        std::memset(&bytes[kRecordAddress - kDefinitionTable], 'B', kDefinitionStride);
    }

    bool Read(uint32_t address, void* out, uint32_t size) override
    {
        if (!inRange(address, size))
        {
            return false;
        }
        std::memcpy(out, &bytes[address - kDefinitionTable], size);
        return true;
    }

    bool Write(uint32_t address, const void* data, uint32_t size) override
    {
        if (!inRange(address, size) || address == failWriteAt)
        {
            return false;
        }
        std::memcpy(&bytes[address - kDefinitionTable], data, size);
        return true;
    }

    Record record(uint32_t address) const
    {
        Record out{};
        std::memcpy(out.data(), &bytes[address - kDefinitionTable], out.size());
        return out;
    }

    uint32_t failWriteAt = 0;

private:
    bool inRange(uint32_t address, uint32_t size) const
    {
        return address >= kDefinitionTable && uint64_t{ address } + size <= kDefinitionTable + bytes.size();
    }

    std::vector<uint8_t> bytes;
};

uint16_t u16(const Record& record, uint32_t offset)
{
    return static_cast<uint16_t>((record[offset] << 8) | record[offset + 1]);
}

} // namespace

TEST_CASE("crossbow_archer_unit_rules", "[ctest][crossbow-archer-unit][local-fast]")
{
    rerevved::tests::ScopedRegistryReset scope;

    SECTION("requests are normalized and validated")
    {
        Rule normalized{};
        REQUIRE(NormalizeRequest(nullptr, normalized) == kInvalidArgument);
        const Rule good = request("unit", 4, 2, 40);
        REQUIRE(NormalizeRequest(&good, normalized) == 0);
        REQUIRE((normalized.attack == 4 && normalized.defense == 2 && normalized.production == 40));

        for (const Rule& bad : { request("unit", -1, 2, 40), request("unit", 128, 2, 40), request("unit", 4, -1, 40), request("unit", 4, 128, 40), request("unit", 4, 2, 0), request("unit", 4, 2, 4), request("unit", 4, 2, 42), request("unit", 4, 2, 640), request("unit", 4, 2, -5), request("", 4, 2, 40), request("Unit", 4, 2, 40) })
        {
            INFO("attack " << bad.attack << " defense " << bad.defense << " production " << bad.production << " id " << bad.ruleId);
            REQUIRE(NormalizeRequest(&bad, normalized) == kInvalidArgument);
        }
        Rule body = good;
        std::strcpy(body.body, "crossbow_archer.xml");
        REQUIRE((NormalizeRequest(&body, normalized) == 0 && std::string(normalized.body) == "crossbow_archer.xml"));
        std::strcpy(body.body, "crossbow archer.xml");
        REQUIRE(NormalizeRequest(&body, normalized) == kInvalidArgument);
        std::memset(body.body, 'a', sizeof(body.body));
        REQUIRE(NormalizeRequest(&body, normalized) == kInvalidArgument);
        Rule reserved        = good;
        reserved.reserved[3] = 1;
        REQUIRE(NormalizeRequest(&reserved, normalized) == kInvalidArgument);
        Rule small       = good;
        small.structSize = sizeof(Rule) - 1;
        REQUIRE(NormalizeRequest(&small, normalized) == kInvalidArgument);

        const Rule largest = request("max", 127, 127, 635);
        const Rule least   = request("min", 0, 0, 5);
        REQUIRE(NormalizeRequest(&largest, normalized) == 0);
        REQUIRE(NormalizeRequest(&least, normalized) == 0);
    }

    SECTION("one rule owns the unit and an identical replay is accepted")
    {
        REQUIRE((!PublishedStats() && RuleCount() == 0));
        Rule       unit{};
        const Rule raw = request("unit", 4, 2, 40);
        REQUIRE(NormalizeRequest(&raw, unit) == 0);
        REQUIRE(publish({ unit }) == 0);
        const auto stats = PublishedStats();
        REQUIRE((stats && stats->attack == 4 && stats->defense == 2 && stats->production == 40 && RuleCount() == 1));

        REQUIRE(publish({ unit }) == 0);
        REQUIRE(RuleCount() == 1);

        Rule       changed{};
        const Rule changedRaw = request("unit", 5, 2, 40);
        REQUIRE(NormalizeRequest(&changedRaw, changed) == 0);
        REQUIRE(publish({ changed }) == kConflict);
        Rule       second{};
        const Rule secondRaw = request("second", 4, 2, 40);
        REQUIRE(NormalizeRequest(&secondRaw, second) == 0);
        REQUIRE(publish({ second }) == kConflict);
        REQUIRE((RuleCount() == 1 && PublishedStats()->attack == 4));
    }

    SECTION("a failed batch leaves the registry unchanged")
    {
        Rule       first{};
        Rule       other{};
        const Rule firstRaw = request("unit", 4, 2, 40);
        const Rule otherRaw = request("other", 4, 2, 40);
        REQUIRE(NormalizeRequest(&firstRaw, first) == 0);
        REQUIRE(NormalizeRequest(&otherRaw, other) == 0);
        REQUIRE(publish({ first, other }) == kConflict);
        REQUIRE((RuleCount() == 0 && !PublishedStats()));
    }

    SECTION("each commit reports the published stats")
    {
        static std::vector<std::optional<Stats>> reports;
        reports.clear();
        SetPublicationListener([](const std::optional<Stats>& stats)
                               {
                                   reports.push_back(stats);
                               });
        Rule       unit{};
        const Rule raw = request("unit", 4, 2, 40);
        REQUIRE(NormalizeRequest(&raw, unit) == 0);
        REQUIRE(publish({ unit }) == 0);
        std::vector<Rule> empty;
        {
            const auto lock = AcquirePublicationLock();
            CommitCandidate(empty);
        }
        SetPublicationListener(nullptr);
        REQUIRE(reports.size() == 2);
        REQUIRE((reports[0] && reports[0]->attack == 4 && reports[0]->defense == 2 && reports[0]->production == 40));
        REQUIRE(!reports[1]);
    }
}

TEST_CASE("crossbow_archer_unit_record", "[ctest][crossbow-archer-unit]")
{
    const Record archer = archerRecord();

    SECTION("a published record keeps the Archer identity and takes the stats")
    {
        const Record record = BuildRecord(archer, Stats{ 4, 2, 40 });
        REQUIRE((record[kAttackOffset] == 4 && record[kDefenseOffset] == 2 && record[kCostOffset] == 8));
        REQUIRE(u16(record, kTechnologyOffset) == kEngineering);
        REQUIRE(u16(record, kHiddenByOffset) == kMassProduction);
        REQUIRE(u16(record, kHiddenBy2Offset) == 0);
        REQUIRE(std::memcmp(record.data(), "Archer", 7) == 0);
        REQUIRE(std::memcmp(record.data() + 0x20, "Archer", 7) == 0);
        for (uint32_t i = 0; i < record.size(); ++i)
        {
            if (i == kAttackOffset || i == kDefenseOffset || i == kCostOffset || (i >= kTechnologyOffset && i < kHiddenBy2Offset + 2))
            {
                continue;
            }
            INFO("offset " << i);
            REQUIRE(record[i] == archer[i]);
        }
    }

    SECTION("an unpublished record is never buildable and keeps the Archer stats")
    {
        const Record record = BuildRecord(archer, std::nullopt);
        REQUIRE(u16(record, kTechnologyOffset) == kNever);
        REQUIRE((record[kAttackOffset] == archer[kAttackOffset] && record[kDefenseOffset] == archer[kDefenseOffset] && record[kCostOffset] == archer[kCostOffset]));
    }

    SECTION("production is five times the cost factor at the limits")
    {
        REQUIRE(BuildRecord(archer, Stats{ 0, 0, 5 })[kCostOffset] == 1);
        REQUIRE(BuildRecord(archer, Stats{ 127, 127, 635 })[kCostOffset] == 127);
        REQUIRE(BuildRecord(archer, Stats{ 127, 127, 635 })[kAttackOffset] == 127);
    }

    SECTION("installing writes record 38 and the Archer hidden-by word")
    {
        FakeMemory memory(archer);
        REQUIRE(InstallRecord(memory, Stats{ 4, 2, 40 }));
        REQUIRE(memory.record(kRecordAddress) == BuildRecord(archer, Stats{ 4, 2, 40 }));
        REQUIRE(u16(memory.record(kArcherAddress), kHiddenByOffset) == kEngineering);

        REQUIRE(InstallRecord(memory, std::nullopt));
        REQUIRE(u16(memory.record(kRecordAddress), kTechnologyOffset) == kNever);
        REQUIRE(u16(memory.record(kArcherAddress), kHiddenByOffset) == kArcherRetailHiddenBy);
    }

    SECTION("an unwritable record reports failure and the count stays native")
    {
        FakeMemory failing(archer);
        failing.failWriteAt = kRecordAddress;
        REQUIRE_FALSE(InstallRecord(failing, Stats{ 4, 2, 40 }));
        REQUIRE(u16(failing.record(kArcherAddress), kHiddenByOffset) == kArcherRetailHiddenBy);
    }
}

TEST_CASE("crossbow_archer_unit_counts", "[ctest][crossbow-archer-unit]")
{
    ClearCounts();

    SECTION("units are counted aside per player and in the totals row")
    {
        CountUnit(0);
        CountUnit(0);
        CountUnit(3);
        REQUIRE((RowCount(0) == 2 && RowCount(3) == 1 && RowCount(1) == 0));
        REQUIRE(RowCount(static_cast<int32_t>(kTotalsRow)) == 3);
        ClearCounts();
        REQUIRE((RowCount(0) == 0 && RowCount(static_cast<int32_t>(kTotalsRow)) == 0));
    }

    SECTION("a barbarian or invalid player counts only in the totals")
    {
        CountUnit(8);
        CountUnit(-1);
        REQUIRE(RowCount(static_cast<int32_t>(kTotalsRow)) == 2);
        for (int32_t row = 0; row < static_cast<int32_t>(kPlayerRows); ++row)
        {
            REQUIRE(RowCount(row) == 0);
        }
    }

    SECTION("a native read of type 38 is served from the side count of its row")
    {
        CountUnit(2);
        CountUnit(2);
        CountUnit(0);
        for (int32_t row = 0; row < static_cast<int32_t>(kCountRows); ++row)
        {
            const uint32_t offset = static_cast<uint32_t>(4 * (38 * row + 38));
            INFO("row " << row);
            REQUIRE(ServeCount(777, offset) == RowCount(row));
        }
        REQUIRE(ServeCount(777, 4 * 38 * 3) == RowCount(2));
        REQUIRE(ServeCount(777, 4 * 38 * 10) == 0);
        REQUIRE(ServeCount(777, 0) == 0);
    }

    SECTION("an offset off a row start keeps the native value")
    {
        CountUnit(0);
        REQUIRE(ServeCount(55, 4 * 38 + 4) == 55);
    }
}

TEST_CASE("crossbow_archer_unit_names", "[ctest][crossbow-archer-unit]")
{
    SECTION("the selector returns identity 43, or 24 for China")
    {
        REQUIRE(NameIdentity(CIVILIZATION_ENGLISH) == kCrossbowArcherNameIdentity);
        REQUIRE(NameIdentity(CIVILIZATION_ROMAN) == 43);
        REQUIRE(NameIdentity(CIVILIZATION_CHINESE) == kChuKoNuNameIdentity);
        REQUIRE(NameIdentity(CIVILIZATION_UNKNOWN) == 43);
    }

    SECTION("the army name replaces the unit name and keeps the army suffix")
    {
        REQUIRE(ArmyName("Crossbow Archer", "Crossbow Archer Army") == "Chu Ko Nu Army");
        REQUIRE(ArmyName("Crossbow Archer", "Crossbow Archers") == "Chu Ko Nus");
        REQUIRE(ArmyName("Crossbow Archer", "") == "Chu Ko Nu");
        REQUIRE(ArmyName("", "Crossbow Archer Army") == "Chu Ko Nu");
        REQUIRE(ArmyName("Longbow", "Crossbow Archer Army") == "Chu Ko Nu");
    }
}
