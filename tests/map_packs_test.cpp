#include "map_packs.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{

using Entry = std::pair<std::string, std::string>;

void putU32(std::vector<uint8_t>& bytes, size_t offset, uint32_t value)
{
    for (int shift = 0; shift < 32; shift += 8)
    {
        bytes[offset++] = static_cast<uint8_t>(value >> shift);
    }
}

std::vector<uint8_t> makeArchive(const std::vector<Entry>& entries)
{
    std::vector<uint8_t> bytes(14, 0);
    putU32(bytes, 0, 6);
    bytes[4] = 'F';
    bytes[5] = 'P';
    bytes[6] = 'K';
    bytes[7] = '_';
    putU32(bytes, 10, static_cast<uint32_t>(entries.size()));
    std::vector<size_t> tails;
    for (const auto& [name, data] : entries)
    {
        const size_t at = bytes.size();
        bytes.resize(at + 4 + ((name.size() + 3) & ~size_t{ 3 }) + 16, 0);
        putU32(bytes, at, static_cast<uint32_t>(name.size()));
        std::copy(name.begin(), name.end(), bytes.begin() + at + 4);
        tails.push_back(bytes.size() - 16);
    }
    for (size_t index = 0; index < entries.size(); ++index)
    {
        const auto& data = entries[index].second;
        putU32(bytes, tails[index] + 8, static_cast<uint32_t>(data.size()));
        putU32(bytes, tails[index] + 12, static_cast<uint32_t>(bytes.size()));
        bytes.insert(bytes.end(), data.begin(), data.end());
    }
    return bytes;
}

std::string scenarioXml(int id, const std::string& map)
{
    return "<S>\n  <EntryInfo>\n    <MAP>" + map + "</MAP>\n    <ID>" + std::to_string(id) +
           "</ID>\n  </EntryInfo>\n</S>\n";
}

rerevved::map_packs::Candidate parse(std::string id, const std::vector<Entry>& entries)
{
    rerevved::map_packs::Candidate candidate{ std::move(id), {} };
    REQUIRE(rerevved::map_packs::ParseArchive(makeArchive(entries), candidate.contents).empty());
    return candidate;
}

} // namespace

TEST_CASE("map pack archive lists its scenarios", "[ctest][map-packs]")
{
    rerevved::map_packs::Contents contents;
    const auto                    archive = makeArchive(
        { { "DLCScenarioData7.xml", scenarioXml(9000, "Island") }, { "Island.map", "map" } });
    REQUIRE(rerevved::map_packs::ParseArchive(archive, contents).empty());
    CHECK(contents.entryNames == std::vector<std::string>{ "DLCScenarioData7.xml", "Island.map" });
    CHECK(contents.slots == std::vector<uint32_t>{ 7 });
    REQUIRE(contents.scenarios.size() == 1);
    CHECK(contents.scenarios[0].id == 9000);
    CHECK(contents.scenarios[0].map == "Island");
}

TEST_CASE("map pack archive refuses retail slots, IDs and malformed tables", "[ctest][map-packs]")
{
    rerevved::map_packs::Contents contents;
    CHECK_FALSE(rerevved::map_packs::ParseArchive(
                    makeArchive({ { "DLCScenarioData0.xml", scenarioXml(9000, "Q") } }), contents)
                    .empty());
    CHECK_FALSE(rerevved::map_packs::ParseArchive(
                    makeArchive({ { "DLCScenarioData5.xml", scenarioXml(27, "Q") } }), contents)
                    .empty());
    CHECK_FALSE(rerevved::map_packs::ParseArchive(makeArchive({ { "Q.map", "map" } }), contents)
                    .empty());
    CHECK_FALSE(rerevved::map_packs::ParseArchive(
                    makeArchive({ { "DLCScenarioData5.xml", "<S><EntryInfo><MAP>Q</MAP></EntryInfo></S>" } }),
                    contents)
                    .empty());

    CHECK_FALSE(rerevved::map_packs::ParseArchive(
                    makeArchive({ { "DLCScenarioData05.xml", scenarioXml(9000, "Q") } }), contents)
                    .empty());

    CHECK(rerevved::map_packs::ParseArchive(makeArchive({ { "DLCScenarioData5.xml", scenarioXml(9000, "Q") },
                                                          { "dlcscenariodata5.xml", scenarioXml(9001, "R") } }),
                                            contents) == "dlcscenariodata5.xml repeats scenario file slot 5");

    auto truncated = makeArchive({ { "DLCScenarioData5.xml", scenarioXml(9000, "Q") } });
    truncated.resize(truncated.size() - 1);
    CHECK_FALSE(rerevved::map_packs::ParseArchive(truncated, contents).empty());
    auto shortTable = makeArchive({ { "DLCScenarioData5.xml", scenarioXml(9000, "Q") } });
    shortTable.resize(30);
    CHECK_FALSE(rerevved::map_packs::ParseArchive(shortTable, contents).empty());
}

TEST_CASE("retail archive rules accept retail slots, IDs and no scenarios", "[ctest][map-packs]")
{
    constexpr rerevved::map_packs::ArchiveRules retail{ 0, 4, 0, 99, false };
    auto                                        parseWith = [&](const std::vector<uint8_t>& archive, rerevved::map_packs::Contents& contents)
    {
        const rerevved::map_packs::ReadAt read = [&](uint64_t offset, std::span<uint8_t> out)
        {
            if (offset > archive.size() || out.size() > archive.size() - offset)
            {
                return false;
            }
            std::copy_n(archive.begin() + static_cast<ptrdiff_t>(offset), out.size(), out.begin());
            return true;
        };
        return rerevved::map_packs::ParseArchive(archive.size(), read, retail, contents);
    };
    rerevved::map_packs::Contents contents;
    REQUIRE(parseWith(makeArchive({ { "DLCScenarioData0.xml", scenarioXml(10, "Victory") } }), contents)
                .empty());
    CHECK(contents.slots == std::vector<uint32_t>{ 0 });
    CHECK(contents.scenarios[0].id == 10);
    CHECK(parseWith(makeArchive({ { "Wonder.xml", "w" } }), contents).empty());
    CHECK(contents.slots.empty());
    CHECK_FALSE(parseWith(makeArchive({ { "DLCScenarioData5.xml", scenarioXml(10, "Q") } }), contents)
                    .empty());
    CHECK_FALSE(parseWith(makeArchive({ { "DLCScenarioData4.xml", scenarioXml(100, "Q") } }), contents)
                    .empty());
}

TEST_CASE("map pack archive reads a large table in parts", "[ctest][map-packs]")
{
    // Past the reader's first 64 KiB, so the table is fetched in several reads.
    std::vector<Entry> entries;
    for (int index = 0; index < 3000; ++index)
    {
        entries.push_back({ "assets/maps/filler_" + std::to_string(index) + ".dds", "x" });
    }
    entries.push_back({ "DLCScenarioData9.xml", scenarioXml(9000, "Q") });
    const auto archive = makeArchive(entries);
    REQUIRE(archive.size() > 128u * 1024u);

    size_t                            reads = 0;
    const rerevved::map_packs::ReadAt read  = [&](uint64_t offset, std::span<uint8_t> out)
    {
        ++reads;
        if (offset > archive.size() || out.size() > archive.size() - offset)
        {
            return false;
        }
        std::copy_n(archive.begin() + static_cast<ptrdiff_t>(offset), out.size(), out.begin());
        return true;
    };
    rerevved::map_packs::Contents contents;
    REQUIRE(rerevved::map_packs::ParseArchive(archive.size(), read, {}, contents).empty());
    CHECK(contents.entryNames.size() == entries.size());
    CHECK(contents.scenarios.size() == 1);
    CHECK(reads > 2);

    const rerevved::map_packs::ReadAt failing = [](uint64_t, std::span<uint8_t>)
    {
        return false;
    };
    CHECK(rerevved::map_packs::ParseArchive(archive.size(), failing, {}, contents) ==
          "dlc.fpk is not a version 6 FPK archive");
}

TEST_CASE("mod archive takes game files and refuses scenario files", "[ctest][map-packs]")
{
    rerevved::map_packs::Contents contents;
    REQUIRE(rerevved::map_packs::ParseModArchive(
                makeArchive({ { "unit_body.xml", "<Body/>" }, { "unit_body_model.gr2", "model" } }), contents)
                .empty());
    CHECK(contents.entryNames == std::vector<std::string>{ "unit_body.xml", "unit_body_model.gr2" });
    CHECK_FALSE(rerevved::map_packs::ParseModArchive(
                    makeArchive({ { "unit_body.xml", "<Body/>" }, { "DLCScenarioData5.xml", scenarioXml(9000, "Q") } }),
                    contents)
                    .empty());
    CHECK_FALSE(rerevved::map_packs::ParseModArchive(makeArchive({}), contents).empty());
    auto truncated = makeArchive({ { "unit_body.xml", "<Body/>" } });
    truncated.resize(truncated.size() - 1);
    CHECK_FALSE(rerevved::map_packs::ParseModArchive(truncated, contents).empty());

    CHECK(rerevved::map_packs::ModContentName("crossbow") == "rr_mod_crossbow");
    CHECK(rerevved::map_packs::ModContentName("").empty());
    CHECK(rerevved::map_packs::ModContentName(std::string(40, 'a')).empty());

    UNSCOPED_INFO("a mod archive repeating an earlier package's entry is refused");
    const std::vector<rerevved::map_packs::Candidate> candidates{
        parse("pack", { { "DLCScenarioData5.xml", scenarioXml(9000, "Q") }, { "Q.map", "map" } }),
        { "first", { { "unit_body.xml" }, {}, {} } },
        { "second", { { "Unit_Body.xml" }, {}, {} } },
    };
    const auto decisions = rerevved::map_packs::SelectPacks(candidates);
    REQUIRE(decisions.size() == 3);
    CHECK((decisions[0].accepted && decisions[1].accepted && !decisions[2].accepted));
}

namespace
{

rerevved::map_packs::Candidate modArchive(std::string id, std::vector<std::string> entries)
{
    return { std::move(id), { std::move(entries), {}, {} } };
}

rerevved::map_packs::RetailNames retailNames(const std::vector<std::string>& base, const std::vector<std::string>& dlc = {})
{
    rerevved::map_packs::RetailNames retail;
    rerevved::map_packs::AddRetailNames(retail, base);
    rerevved::map_packs::AddRetailNames(retail, dlc);
    return retail;
}

} // namespace

TEST_CASE("mod archive repeating a base retail file is refused", "[ctest][map-packs]")
{
    const std::vector<rerevved::map_packs::Candidate> mods = {
        modArchive("sea", { "upgrade_sea_icon.dds", "upgrade_blitz.dds", "upgrade_other.dds" }),
        modArchive("clean", { "upgrade_clean_icon.dds" }),
    };
    const auto decisions = rerevved::map_packs::SelectModArchives({}, mods, retailNames({ "upgrade_blitz.dds", "units.xml" }));
    REQUIRE(decisions.size() == 2);
    CHECK_FALSE(decisions[0].accepted);
    CHECK(decisions[0].reason == "entry upgrade_blitz.dds repeats a retail file");
    CHECK(decisions[1].accepted);
}

TEST_CASE("mod archive repeating a retail DLC file is refused", "[ctest][map-packs]")
{
    const std::vector<rerevved::map_packs::Candidate> mods      = { modArchive("sea", { "wonder_extra.xml" }) };
    const auto                                        decisions = rerevved::map_packs::SelectModArchives({}, mods, retailNames({ "units.xml" }, { "wonder_extra.xml" }));
    REQUIRE(decisions.size() == 1);
    CHECK_FALSE(decisions[0].accepted);
    CHECK(decisions[0].reason == "entry wonder_extra.xml repeats a retail file");
}

TEST_CASE("retail file names match without case", "[ctest][map-packs]")
{
    const std::vector<rerevved::map_packs::Candidate> mods = {
        modArchive("upper_mod", { "UPGRADE_BLITZ.DDS" }),
        modArchive("lower_mod", { "unit_body.xml" }),
    };
    const auto decisions = rerevved::map_packs::SelectModArchives({}, mods, retailNames({ "Upgrade_Blitz.dds", "UNIT_BODY.XML" }));
    REQUIRE(decisions.size() == 2);
    CHECK(decisions[0].reason == "entry UPGRADE_BLITZ.DDS repeats a retail file");
    CHECK(decisions[1].reason == "entry unit_body.xml repeats a retail file");
}

TEST_CASE("lookup hash folds case and matches the guest fixtures", "[ctest][map-packs]")
{
    CHECK(rerevved::map_packs::LookupHash("DLCScenarioData0.xml") == 0xFFCABF5Cu);
    CHECK(rerevved::map_packs::LookupHash("ORIGINAL.map") == 0xCA148333u);
    CHECK(rerevved::map_packs::LookupHash("ORIGINAL.MAP") == rerevved::map_packs::LookupHash("original.map"));
}

TEST_CASE("mod archive sharing a retail lookup hash is refused", "[ctest][map-packs]")
{
    // Different names, same hash.
    REQUIRE(rerevved::map_packs::LookupHash("zz_0003gx_vdlr.dds") == rerevved::map_packs::LookupHash("archer.xml"));
    const std::vector<rerevved::map_packs::Candidate> mods = { modArchive("collider", { "zz_0003gx_vdlr.dds" }) };

    const auto decisions = rerevved::map_packs::SelectModArchives({}, mods, retailNames({ "archer.xml" }));
    REQUIRE(decisions.size() == 1);
    CHECK_FALSE(decisions[0].accepted);
    CHECK(decisions[0].reason == "entry zz_0003gx_vdlr.dds shares a lookup hash with a retail file");
}

TEST_CASE("mod archive with no retail name is accepted and a pack is not checked against retail", "[ctest][map-packs]")
{
    // The pack holds a name the retail files also hold; only mod archives are subject to the check.
    const std::vector<rerevved::map_packs::Candidate> packs = {
        parse("pack", { { "DLCScenarioData5.xml", scenarioXml(9000, "Q") }, { "units.xml", "pack" } }),
    };
    const auto                                        retail    = retailNames({ "units.xml" });
    const std::vector<rerevved::map_packs::Candidate> mods      = { modArchive("sea", { "upgrade_sea_icon.dds" }) };
    const auto                                        decisions = rerevved::map_packs::SelectModArchives(packs, mods, retail);
    REQUIRE(decisions.size() == 1);
    CHECK(decisions[0].accepted);
    CHECK(rerevved::map_packs::SelectPacks(packs)[0].accepted);
}

TEST_CASE("mod archive repeating a pack entry is refused after the retail check", "[ctest][map-packs]")
{
    const std::vector<rerevved::map_packs::Candidate> packs = {
        parse("pack", { { "DLCScenarioData5.xml", scenarioXml(9000, "Q") }, { "Q.map", "map" } }),
    };
    const std::vector<rerevved::map_packs::Candidate> mods = {
        modArchive("retail_clash", { "q.map", "shared.dds", "retail.dds" }),
        modArchive("pack_clash", { "Q.MAP" }),
        modArchive("first_free", { "shared.dds" }),
        modArchive("second_free", { "SHARED.dds" }),
    };
    const auto decisions = rerevved::map_packs::SelectModArchives(packs, mods, retailNames({ "retail.dds" }));
    REQUIRE(decisions.size() == 4);
    // q.map would also clash with the pack, but the retail check runs first.
    CHECK_FALSE(decisions[0].accepted);
    CHECK(decisions[0].reason == "entry retail.dds repeats a retail file");
    CHECK_FALSE(decisions[1].accepted);
    CHECK(decisions[1].reason == "archive entry Q.MAP is already provided");
    // A refused archive claims no entry, so its shared.dds stays free for the next one.
    CHECK(decisions[2].accepted);
    CHECK_FALSE(decisions[3].accepted);
}

TEST_CASE("unreadable retail names refuse every mod archive", "[ctest][map-packs]")
{
    rerevved::map_packs::RetailNames retail                = retailNames({ "units.xml" });
    retail.unreadable                                      = "pedia.FPK table is truncated";
    const std::vector<rerevved::map_packs::Candidate> mods = {
        modArchive("first", { "a.dds" }),
        modArchive("second", { "b.dds" }),
    };
    const auto decisions = rerevved::map_packs::SelectModArchives({}, mods, retail);
    REQUIRE(decisions.size() == 2);
    for (const auto& decision : decisions)
    {
        CHECK_FALSE(decision.accepted);
        CHECK(decision.reason == "retail file names are unreadable (pedia.FPK table is truncated)");
    }
}

TEST_CASE("only mods whose script was accepted keep their archive", "[ctest][map-packs]")
{
    const std::vector<rerevved::map_packs::ModContent> mods = {
        { "accepted", "mods/accepted/content", true },
        { "rejected", "mods/rejected/content", false },
        { "second", "mods/second/content", true },
    };
    const auto selected = rerevved::map_packs::SelectActiveMods(mods);
    REQUIRE(selected.active.size() == 2);
    CHECK(selected.active[0].id == "accepted");
    CHECK(selected.active[1].id == "second");
    CHECK(selected.skipped == std::vector<std::string>{ "rejected" });
    CHECK(rerevved::map_packs::SelectActiveMods({}).active.empty());
}

TEST_CASE("archive entry names are read from the table alone", "[ctest][map-packs]")
{
    // Scenario-looking names and a payload far past the table: neither is parsed or read.
    const auto                        archive   = makeArchive({ { "DLCScenarioData0.xml", "not xml" }, { "pedia_page.dds", std::string(2u * 1024u * 1024u, 'x') }, { "Units.XML", "u" } });
    uint64_t                          requested = 0;
    const rerevved::map_packs::ReadAt read      = [&](uint64_t offset, std::span<uint8_t> out)
    {
        if (offset > archive.size() || out.size() > archive.size() - offset)
        {
            return false;
        }
        requested += out.size();
        std::copy_n(archive.begin() + static_cast<ptrdiff_t>(offset), out.size(), out.begin());
        return true;
    };
    std::vector<std::string> names;
    CHECK(rerevved::map_packs::ReadEntryNames("pedia.FPK", archive.size(), read, names).empty());
    CHECK(names == std::vector<std::string>{ "DLCScenarioData0.xml", "pedia_page.dds", "Units.XML" });
    CHECK(requested < 128u * 1024u);

    const rerevved::map_packs::ReadAt failing = [](uint64_t, std::span<uint8_t>)
    {
        return false;
    };
    CHECK(rerevved::map_packs::ReadEntryNames("pedia.FPK", archive.size(), failing, names) == "pedia.FPK is not a version 6 FPK archive");
    auto truncated = archive;
    truncated.resize(30);
    const rerevved::map_packs::ReadAt shortRead = [&](uint64_t offset, std::span<uint8_t> out)
    {
        if (offset > truncated.size() || out.size() > truncated.size() - offset)
        {
            return false;
        }
        std::copy_n(truncated.begin() + static_cast<ptrdiff_t>(offset), out.size(), out.begin());
        return true;
    };
    CHECK(rerevved::map_packs::ReadEntryNames("pedia.FPK", truncated.size(), shortRead, names) == "pedia.FPK table is truncated");
}

TEST_CASE("archive entry names over the length bound are refused", "[ctest][map-packs]")
{
    const auto read = [](const std::vector<uint8_t>& archive)
    {
        return [&archive](uint64_t offset, std::span<uint8_t> out)
        {
            if (offset > archive.size() || out.size() > archive.size() - offset)
            {
                return false;
            }
            std::copy_n(archive.begin() + static_cast<ptrdiff_t>(offset), out.size(), out.begin());
            return true;
        };
    };
    std::vector<std::string> names;
    const auto               atBound = makeArchive({ { std::string(260, 'a'), "x" } });
    CHECK(rerevved::map_packs::ReadEntryNames("pedia.FPK", atBound.size(), read(atBound), names).empty());
    const auto tooLong = makeArchive({ { std::string(261, 'a'), "x" } });
    CHECK(rerevved::map_packs::ReadEntryNames("pedia.FPK", tooLong.size(), read(tooLong), names) == "pedia.FPK entry name is too long");
}

TEST_CASE("map pack archive ignores commented scenarios", "[ctest][map-packs]")
{
    rerevved::map_packs::Contents contents;
    const auto                    xml = "<S>\n<!-- <EntryInfo><MAP>Old</MAP><ID>12</ID></EntryInfo> -->\n" +
                                        scenarioXml(9000, "Q") + "</S>\n";
    REQUIRE(rerevved::map_packs::ParseArchive(makeArchive({ { "DLCScenarioData5.xml", xml } }),
                                              contents)
                .empty());
    REQUIRE(contents.scenarios.size() == 1);
    CHECK(contents.scenarios[0].map == "Q");
}

TEST_CASE("map pack content names fit XContent", "[ctest][map-packs]")
{
    CHECK(rerevved::map_packs::ContentName("island") == "rr_island");
    CHECK(rerevved::map_packs::ContentName(std::string(39, 'a')).size() == 42);
    CHECK(rerevved::map_packs::ContentName(std::string(40, 'a')).empty());
    CHECK(rerevved::map_packs::ContentName("a/b").empty());
    CHECK(rerevved::map_packs::ContentName("").empty());
}

TEST_CASE("map packs refuse a clash with an earlier accepted pack", "[ctest][map-packs]")
{
    const std::vector<rerevved::map_packs::Candidate> candidates = {
        parse("first", { { "DLCScenarioData5.xml", scenarioXml(9000, "Q") }, { "Q.map", "a" } }),
        parse("same_map", { { "DLCScenarioData6.xml", scenarioXml(9001, "q") }, { "R.map", "b" } }),
        parse("same_id", { { "DLCScenarioData6.xml", scenarioXml(9000, "R") }, { "R.map", "b" } }),
        parse("same_slot", { { "dlcscenariodata5.xml", scenarioXml(9002, "S") } }),
        parse("second", { { "DLCScenarioData6.xml", scenarioXml(9001, "R") }, { "R.map", "b" } }),
        parse("own_clash", { { "DLCScenarioData7.xml", scenarioXml(9003, "T") + scenarioXml(9004, "T") } }),
    };
    const auto decisions = rerevved::map_packs::SelectPacks(candidates);
    REQUIRE(decisions.size() == 6);
    CHECK_FALSE(decisions[5].accepted);
    CHECK(decisions[5].reason == "MAP T is already provided");
    CHECK(decisions[0].accepted);
    CHECK_FALSE(decisions[1].accepted);
    CHECK(decisions[1].reason == "MAP q is already provided");
    CHECK_FALSE(decisions[2].accepted);
    CHECK(decisions[2].reason == "scenario ID 9000 is already provided");
    CHECK_FALSE(decisions[3].accepted);
    CHECK(decisions[3].reason == "archive entry dlcscenariodata5.xml is already provided");
    CHECK(decisions[4].accepted);
    CHECK(rerevved::map_packs::ContentName("island") == "rr_island");
}

TEST_CASE("map pack save headers name their scenario", "[ctest][map-packs]")
{
    using rerevved::map_packs::SaveScenarioId;
    CHECK(SaveScenarioId("100,10,-4000,2,8,11,10,2026,0,47,0,105") == 105);
    CHECK(SaveScenarioId("100,12,-4000,4,29,11,9,2026,17,15,0,-1") == -1);
    CHECK_FALSE(SaveScenarioId("100,10,-4000,2,8,11,10,2026,0,47,105"));
    CHECK_FALSE(SaveScenarioId("100,10,-4000,2,8,11,10,2026,0,47,0,105x"));
    CHECK_FALSE(SaveScenarioId("100,10,-4000,2,8,11,10,2026,0,47,0,"));
    CHECK_FALSE(SaveScenarioId(""));
}

TEST_CASE("map packs hold only their DLC archive", "[ctest][map-packs]")
{
    namespace fs     = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root  = fs::temp_directory_path() / ("rerevved_map_pack_test_" + std::to_string(stamp));
    fs::create_directories(root / "map-pack");
    std::ofstream(root / "map-pack" / "dlc.fpk", std::ios::binary) << "fpk";
    CHECK(rerevved::map_packs::CheckPackFiles(root).empty());

    fs::create_directories(root / "ui");
    std::ofstream(root / "ui" / "logo.dds", std::ios::binary) << "dds";
    CHECK(rerevved::map_packs::CheckPackFiles(root) == "assets/ui/logo.dds is not part of a map pack");

    std::error_code ec;
    fs::remove_all(root, ec);
}
