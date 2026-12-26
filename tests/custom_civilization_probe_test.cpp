#include "ai_civilizations.h"
#include "civilization_bonus_rules.h"
#include "custom_civilization_lobby.h"
#include "custom_civilization_probe.h"
#include "mod_script_rules.h"
#include "registry_scope.hpp"
#include "retail_ui_art.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <toml++/toml.hpp>

#include <rex/kernel/init.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>

void ApplyAssetFileOverride(PPCRegister& stackPointer, PPCRegister& returnedDataPointer, PPCRegister& requestedName);

namespace
{

namespace probe      = rerevved::custom_civilization_probe;
namespace definition = rerevved::custom_civilization;
namespace bonus      = rerevved::civilization_bonus;

namespace
{

constexpr std::string_view kValidDefinition = R"(
civilization = "Canadians"
leader = "Macdonald"
colour = "#8C1024"
cities = ["A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P"]
starting_bonus = "A Market."
[era_bonuses]
ancient = "+1 food from Forests"
medieval = "1/2 cost Market"
industrial = "+1 Rifleman defense"
modern = "Knowledge of Railroad"
)";

std::string edited(std::string_view from, std::string_view to)
{
    std::string  text(kValidDefinition);
    const size_t at = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    return text;
}

std::vector<uint8_t> ddsImage(uint32_t width, uint32_t height)
{
    std::vector<uint8_t> file(128 + size_t{ width } * height * 4);
    const auto           word = [&file](size_t at, uint32_t value)
    {
        for (uint32_t byte = 0; byte < 4; ++byte)
        {
            file[at + byte] = static_cast<uint8_t>(value >> (8 * byte));
        }
    };
    file[0] = 'D';
    file[1] = 'D';
    file[2] = 'S';
    file[3] = ' ';
    word(4, 124);
    word(12, height);
    word(16, width);
    word(76, 32);
    word(80, 0x41);
    word(88, 32);
    word(92, 0x00FF0000);
    word(96, 0x0000FF00);
    word(100, 0x000000FF);
    word(104, 0xFF000000);
    return file;
}

} // namespace

TEST_CASE("custom_civilization_definition", "[ctest][custom-civilization-probe]")
{
    std::string error;

    UNSCOPED_INFO("a valid definition");
    const auto parsed = definition::ParseDefinition(kValidDefinition, error);
    REQUIRE(parsed);
    CHECK(parsed->civilization == "Canadians");
    CHECK(parsed->leader == "Macdonald");
    CHECK(parsed->colour == 0xFF8C1024u);
    CHECK(parsed->cities[0] == "A");
    CHECK(parsed->cities[15] == "P");
    CHECK(parsed->startingBonus == "A Market.");
    CHECK(parsed->specialUnits.empty());
    CHECK(parsed->eraBonuses[3] == "Knowledge of Railroad");
    CHECK(parsed->leaderFigure.empty());
    CHECK(!parsed->uniqueUnit);
    CHECK_FALSE(parsed->winAchievementEnabled);
    CHECK(parsed->achievementWin.empty());

    const auto withAchievement = definition::ParseDefinition(
        edited("starting_bonus = \"A Market.\"", "starting_bonus = \"A Market.\"\n[achievements]\nwin = \"achievement_win.dds\""), error);
    REQUIRE(withAchievement);
    CHECK(withAchievement->winAchievementEnabled);
    CHECK(withAchievement->achievementWin.empty());

    UNSCOPED_INFO("rejected definitions name the key");
    const auto rejected = [&error](const std::string& text)
    {
        error.clear();
        CHECK(!definition::ParseDefinition(text, error));
        return error;
    };
    CHECK(rejected("civilization = ").starts_with("not valid TOML"));
    CHECK(rejected(edited("civilization = \"Canadians\"", "")).starts_with("civilization:"));
    CHECK(rejected(edited("\"Macdonald\"", "\"\"")).starts_with("leader:"));
    CHECK(rejected(edited("\"Macdonald\"", "\"" + std::string(64, 'x') + "\"")).starts_with("leader:"));
    CHECK(rejected(edited("#8C1024", "8C1024")).starts_with("colour:"));
    CHECK(rejected(edited("#8C1024", "#8C10ZZ")).starts_with("colour:"));
    CHECK(rejected(edited("\"O\", \"P\"", "\"O\"")).starts_with("cities:"));
    CHECK(rejected(edited("\"P\"]", "\"P\", \"Q\"]")).starts_with("cities:"));
    CHECK(rejected(edited("\"A\",", "\"\",")).starts_with("cities:"));
    CHECK(rejected(edited("starting_bonus = \"A Market.\"", "starting_bonus = 4")).starts_with("starting_bonus:"));
    CHECK(rejected(edited("1/2 cost Market", "@LBTEXT")).starts_with("era_bonuses.medieval:"));
    CHECK(rejected(edited("1/2 cost Market", "50% cost Market")).starts_with("era_bonuses.medieval:"));
    CHECK(rejected(edited("1/2 cost Market", std::string(81, 'x'))).starts_with("era_bonuses.medieval:"));
    CHECK(rejected(edited("modern = \"Knowledge of Railroad\"", "")).starts_with("era_bonuses.modern:"));
    CHECK(rejected(edited("[era_bonuses]", "[other]")).starts_with("era_bonuses:"));
    CHECK(definition::ParseDefinition(edited("1/2 cost Market", std::string(80, 'x')), error));

    UNSCOPED_INFO("the leader figure is an optional file stem");
    const auto withFigure = [](std::string_view value)
    {
        return edited("starting_bonus = \"A Market.\"", "starting_bonus = \"A Market.\"\nleader_figure = " + std::string(value));
    };
    const auto figure = definition::ParseDefinition(withFigure("\"can_macdonald\""), error);
    REQUIRE(figure);
    CHECK(figure->leaderFigure == "can_macdonald");
    CHECK(definition::ParseDefinition(withFigure("\"a\""), error));
    CHECK(definition::ParseDefinition(withFigure("\"" + std::string(31, '9') + "\""), error));
    CHECK(rejected(withFigure("\"\"")).starts_with("leader_figure:"));
    CHECK(rejected(withFigure("\"" + std::string(32, 'a') + "\"")).starts_with("leader_figure:"));
    CHECK(rejected(withFigure("\"Can_Macdonald\"")).starts_with("leader_figure:"));
    CHECK(rejected(withFigure("\"can-macdonald\"")).starts_with("leader_figure:"));
    CHECK(rejected(withFigure("\"can macdonald\"")).starts_with("leader_figure:"));
    CHECK(rejected(withFigure("\"can_macdonald.xml\"")).starts_with("leader_figure:"));
    CHECK(rejected(withFigure("4")).starts_with("leader_figure:"));

    const auto withBadAchievement = [](std::string_view value)
    {
        return edited("starting_bonus = \"A Market.\"", "starting_bonus = \"A Market.\"\n[achievements]\nwin = " + std::string(value));
    };
    CHECK(rejected(withBadAchievement("\"win.dds\"")).starts_with("achievements.win:"));
    CHECK(rejected(withBadAchievement("4")).starts_with("achievements.win:"));

    UNSCOPED_INFO("the unique unit renames a retail base unit");
    const auto withUnit = [](std::string_view table)
    {
        return edited("starting_bonus = \"A Market.\"", "starting_bonus = \"A Market.\"\nunique_unit = " + std::string(table));
    };
    const auto unit = definition::ParseDefinition(withUnit(R"({ base = "Riflemen", name = "Mountie", army = "Mountie Army" })"), error);
    REQUIRE(unit);
    REQUIRE(unit->uniqueUnit);
    CHECK(unit->uniqueUnit->unitType == 10);
    CHECK(unit->uniqueUnit->name == "Mountie");
    CHECK(unit->uniqueUnit->army == "Mountie Army");
    CHECK(rejected(withUnit(R"({ base = "Rifleman", name = "M", army = "M" })")).starts_with("unique_unit.base:"));
    CHECK(rejected(withUnit(R"({ base = "Riflemen", army = "M" })")).starts_with("unique_unit.name:"));
    CHECK(rejected(withUnit(R"({ base = "Riflemen", name = "M", army = "@M" })")).starts_with("unique_unit.army:"));
    CHECK(rejected(withUnit("4")).starts_with("unique_unit:"));
    CHECK(definition::BaseUnitType("Warrior") == 6);
    CHECK(definition::BaseUnitType("Fighter") == 26);
    CHECK(!definition::BaseUnitType("Settlers"));
    CHECK(!definition::BaseUnitType("not used"));

    UNSCOPED_INFO("image sizes");
    const auto small = definition::DdsImageSize(ddsImage(128, 128));
    REQUIRE(small);
    CHECK(small->width == 128);
    CHECK(small->height == 128);
    const auto large = definition::DdsImageSize(ddsImage(360, 304));
    REQUIRE(large);
    CHECK(large->width == 360);
    CHECK(large->height == 304);
    std::vector<uint8_t> image = ddsImage(128, 128);
    image.pop_back();
    CHECK(!definition::DdsImageSize(image));
    image    = ddsImage(128, 128);
    image[0] = 'X';
    CHECK(!definition::DdsImageSize(image));
    image     = ddsImage(128, 128);
    image[88] = 24;
    CHECK(!definition::DdsImageSize(image));
    image     = ddsImage(128, 128);
    image[76] = 0;
    CHECK(!definition::DdsImageSize(image));
    image = ddsImage(128, 128);
    image.push_back(0);
    CHECK(!definition::DdsImageSize(image));
    CHECK(!definition::DdsImageSize(std::span<const uint8_t>(image).first(100)));

    UNSCOPED_INFO("a civilization package loads through the catalog");
    const auto mods = std::filesystem::temp_directory_path() / ("rerevved-custom-civilization-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directory(mods));
    const auto writePackage = [&mods](std::string_view id, std::string_view content, uint32_t largeHeight)
    {
        const auto folder = mods / id;
        std::filesystem::create_directories(folder);
        std::ofstream(folder / "mod.toml") << "manifest_version = 2\n[mod]\nid = \"" << id << "\"\nname = \"Test\"\nversion = \"1.0\"\n"
                                           << content;
        std::ofstream(folder / "people.toml") << kValidDefinition;
        const auto writeImage = [&folder](std::string_view name, uint32_t width, uint32_t height)
        {
            const auto image = ddsImage(width, height);
            std::ofstream(folder / name, std::ios::binary).write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
        };
        writeImage(definition::kIconFile, 128, 128);
        writeImage(definition::kLeaderFile, 128, 128);
        writeImage(definition::kLeaderLargeFile, 360, largeHeight);
    };
    writePackage("first", "[content]\nkind = \"civilization\"\ndefinition = \"people.toml\"\n", 296);
    writePackage("second", "[content]\nkind = \"civilization\"\ndefinition = \"people.toml\"\n", 348);
    writePackage("third", "[content]\nkind = \"civilization\"\ndefinition = \"people.toml\"\n", 348);
    writePackage("fourth", "[content]\nkind = \"civilization\"\ndefinition = \"people.toml\"\n", 348);
    writePackage("fifth", "[content]\nkind = \"civilization\"\ndefinition = \"people.toml\"\n", 348);
    writePackage("unit", "[content]\nkind = \"unit\"\n", 348);
    auto catalog = rex::system::DiscoverModCatalog(mods, "1.0.0");
    REQUIRE(catalog.packages.size() == 6);
    for (const auto& package : catalog.packages)
    {
        INFO(package.id);
        REQUIRE(package.status == rex::system::ModPackageStatus::kReady);
    }

    const auto direct = definition::LoadDefinition(mods / "second", "people.toml", error);
    INFO(error);
    REQUIRE(direct);
    CHECK(direct->civilization == "Canadians");
    CHECK(direct->icon.size() == 65664);
    CHECK(definition::DdsImageSize(direct->leaderLarge)->height == 348);
    CHECK(!definition::LoadDefinition(mods / "second", "absent.toml", error));
    CHECK(error.starts_with("absent.toml:"));
    CHECK(!definition::LoadDefinition(mods / "first", "people.toml", error));
    CHECK(error.starts_with("leader_large.dds:"));

    definition::SetLoaded({});
    probe::LoadFromPackages(catalog);
    CHECK(!probe::Enabled());
    CHECK(probe::LoadedPackageIds().empty());
    const std::vector<std::string> inLoadOrder = { "third", "second", "fourth" };
    catalog.SetActive("unit", true, 0);
    catalog.SetActive("first", true, 1);
    catalog.SetActive("third", true, 2);
    catalog.SetActive("second", true, 3);
    catalog.SetActive("fourth", true, 4);
    catalog.SetActive("fifth", true, 5);
    probe::LoadFromPackages(catalog);
    CHECK(probe::Enabled());
    CHECK(definition::LoadedCount() == 3);
    CHECK(probe::LoadedPackageIds() == inLoadOrder);
    CHECK(definition::PackageId(17) == "third");
    CHECK(definition::PackageId(18) == "second");
    CHECK(definition::PackageId(19) == "fourth");
    CHECK(definition::PackageId(16).empty());
    CHECK(definition::PackageId(20).empty());
    CHECK(definition::Find(19) != nullptr);
    CHECK(definition::Find(20) == nullptr);
    CHECK(definition::Find(16) == nullptr);
    catalog.SetActive("second", false);
    catalog.SetActive("third", false);
    probe::LoadFromPackages(catalog);
    CHECK(probe::LoadedPackageIds() == std::vector<std::string>{ "fourth", "fifth" });
    CHECK(definition::Find(19) == nullptr);
    catalog.SetActive("fourth", false);
    catalog.SetActive("fifth", false);
    probe::LoadFromPackages(catalog);
    CHECK(!probe::Enabled());
    CHECK(probe::LoadedPackageIds().empty());
    std::filesystem::remove_all(mods);

    UNSCOPED_INFO("the selection row is built from the definition");
    const auto row = probe::BuildSelectionRow(*parsed, 0);
    CHECK(row[0] == "civ17");
    const uint32_t firstScreen = probe::NextSelectionScreen();
    probe::SetSelectionRow(16);
    probe::SetSelectionRow(-1); // Builder skipped custom rows.
    probe::SetSelectionRow(-1); // Next builder starts.
    const uint32_t secondScreen = probe::NextSelectionScreen();
    CHECK(secondScreen == firstScreen + 1);
    probe::SetSelectionRow(16);
    probe::SetSelectionRow(-1);
    const uint32_t thirdScreen = probe::NextSelectionScreen();
    CHECK(thirdScreen == secondScreen + 1);
    constexpr std::string_view selection = "GFX_ChooseCiv.gfx";
    CHECK(probe::SelectionMovieCopyName(selection, firstScreen).empty());
    const auto secondName = probe::SelectionMovieCopyName(selection, secondScreen);
    const auto thirdName  = probe::SelectionMovieCopyName(selection, thirdScreen);
    CHECK(secondName != thirdName);
    CHECK(probe::SelectionMovieCopyName("./GFX_ChooseCiv", thirdScreen) == "./GFX_ChooseCiv_rr3");
    CHECK(probe::ProbeMovieFromName(secondName) == probe::ProbeMovie::SelectionCopy);
    CHECK(probe::ProbeMovieFromName(thirdName) == probe::ProbeMovie::SelectionCopy);
    CHECK(probe::SelectionMovieCopyName("ui/GFX_ChooseCiv.swf", thirdScreen) == "ui/GFX_ChooseCiv_rr3.swf");
    CHECK(probe::ProbeMovieFromName("ui/gfx_chooseciv_RR3.gfx") == probe::ProbeMovie::SelectionCopy);
    CHECK(probe::SelectionMovieCopyName("GFX_CivIcon.gfx", thirdScreen).empty());
    CHECK(probe::ProbeMovieFromName("gfx_chooseciv_rr3a.gfx") == probe::ProbeMovie::None);
    for (size_t slot = 0; slot < definition::kMaxCustomCivilizations; ++slot)
    {
        const auto first  = probe::BuildSelectionRow(*parsed, slot, firstScreen);
        auto       second = probe::BuildSelectionRow(*parsed, slot, secondScreen);
        const auto third  = probe::BuildSelectionRow(*parsed, slot, thirdScreen);
        CHECK(first == third);
        CHECK(first[0] == probe::ArtText(slot));
        CHECK(second[0] == "alt" + std::to_string(17 + slot));
        CHECK(second[0].size() == first[0].size());
        CHECK(second[0] > probe::kSelectionReplacementEntry);
        for (const auto& art : { first[0], second[0], third[0] })
        {
            CHECK(probe::IconFileSlot("CIV_" + art + ".dds") == slot);
            for (const bool large : { false, true })
            {
                const auto portrait = probe::LeaderPortraitFile(std::string(large ? "LDR_Lrg_" : "LDR_") + art + ".dds");
                REQUIRE(portrait);
                CHECK(portrait->slot == slot);
                CHECK(portrait->large == large);
            }
        }
        second[0] = first[0];
        CHECK(second == first);
    }
    CHECK(probe::BuildSelectionRow(*parsed, 1)[0] == "civ18");
    CHECK(probe::BuildSelectionRow(*parsed, 2)[0] == "civ19");
    CHECK(row[1] == "Macdonald");
    CHECK(row[2] == "Canadians");
    CHECK(row[3] == "Ancient:\n+1 food from Forests\nMedieval:\n1/2 cost Market\nIndustrial:\n+1 Rifleman defense\nModern:\nKnowledge of Railroad");
    CHECK(row[4] == "A Market.");
    CHECK(row[5] == "Special Units");
    CHECK(row[6].empty());
    CHECK(row[9] == "17");
    CHECK(row[16] == "dim");
}

struct AliasSite
{
    void (*hook)(PPCRegister&);
    uint32_t stride;
    uint32_t address;
};

struct CountSite
{
    void (*hook)(PPCRegister&);
    uint32_t address;
};

struct SkipSite
{
    bool (*hook)(PPCRegister&);
    uint32_t address;
};

#define ALIAS_ENTRY(address, stride) { &CivProbeAlias##address, stride, 0x##address },
#define COUNT_ENTRY(address)         { &CivProbeNameCount##address, 0x##address },
#define STANDIN_ENTRY(address)       { &CivProbeStandIn##address, 0x##address },
#define SKIP_ENTRY(address)          { &CivProbeSkipWinHistory##address, 0x##address },

const AliasSite kAliasSites[]   = { CUSTOM_CIVILIZATION_PROBE_ALIAS_SITES(ALIAS_ENTRY) };
const CountSite kCountSites[]   = { CUSTOM_CIVILIZATION_PROBE_NAME_COUNT_SITES(COUNT_ENTRY) };
const CountSite kStandInSites[] = { CUSTOM_CIVILIZATION_PROBE_STANDIN_SITES(STANDIN_ENTRY) };
const SkipSite  kSkipSites[]    = { CUSTOM_CIVILIZATION_PROBE_SKIP_SITES(SKIP_ENTRY) };

PPCRegister registerWith(uint64_t value)
{
    PPCRegister reg{};
    reg.u64 = value;
    return reg;
}

} // namespace

// Content tools read the limits from this table, so it must state the constants.
TEST_CASE("custom_civilization_bundled_canada", "[ctest][custom-civilization-probe]")
{
    const std::filesystem::path mods{ REREVVED_BUNDLED_MODS_DIR };
    if (!std::filesystem::is_directory(mods))
        SKIP("Assemble the bundled mods before checking Canada");
    const auto                                 source = mods / "canada";
    const rerevved::tests::ScopedRegistryReset registryScope;
    const auto                                 rulesHost = rerevved::CreateModScriptRulesHost();
    auto                                       shipped   = rex::system::DiscoverModCatalog(mods, "1.0.0", rex::system::kModPluginAbiVersion, rulesHost->contracts());
    REQUIRE(shipped.Find("canada"));
    CHECK(shipped.Find("canada")->diagnostics.empty());
    shipped.SetActive("canada", true, 0);
    // Lua publishes before the definition is installed.
    const auto  rules   = rex::system::RunModScriptFile(source, "rules.lua");
    const auto* package = shipped.Find("canada");
    REQUIRE(rules.ok);
    REQUIRE(rulesHost->Publish({ package->id, package->entry, package->api, package->api_version, package->required_domains, rules.value }).published);
    CHECK(bonus::RuleCount() == 5);
    CHECK(bonus::Current(0)->technologies.empty());
    probe::LoadFromPackages(shipped);
    CHECK(bonus::Current(0)->technologies.size() == 1);
    CHECK(bonus::Current(0)->TerrainYield(0, probe::kTerrainForest, bonus::kComponentFood, 1) == 2);
    CHECK(bonus::Current(0)->startingBuildings == std::vector<int32_t>{ probe::kBuildingMarket });
    CHECK(bonus::Current(1)->technologies.empty());
    REQUIRE(probe::LoadedPackageIds() == std::vector<std::string>{ "canada" });
    const auto* canada = definition::Find(17);
    REQUIRE(canada);
    CHECK(canada->civilization == "Canadians");
    CHECK(canada->leaderFigure == "can_macdonald");
    CHECK(!canada->music.empty());
    CHECK(!canada->musicShort.empty());
    REQUIRE(canada->voice.clips.size() == 20);
    for (const auto& clip : canada->voice.clips)
    {
        CAPTURE(clip.code);
        const auto file    = "can92vox" + std::to_string(clip.code) + ".mp3";
        const auto request = probe::VoiceFileRequest(file);
        REQUIRE(request);
        CHECK(request->civilization == 17);
        CHECK(request->code == clip.code);
        CHECK(!clip.bytes.empty());
    }
    CHECK(canada->cities[0] == "Ottawa");
    const auto iconByte = [canada](uint32_t row, uint32_t column, uint32_t channel)
    {
        return canada->icon[128 + (row * 128 + column) * 4 + channel];
    };
    CHECK(iconByte(0, 0, 3) == 0);
    CHECK(iconByte(64, 50, 3) == 255);
    CHECK(iconByte(64, 50, 0) > 240);
    CHECK(iconByte(64, 64, 3) == 255);
    CHECK(iconByte(64, 64, 0) < 16);
    CHECK(definition::DdsImageSize(canada->leaderLarge)->height == 348);
    REQUIRE(canada->achievementWin.size() == 65664);
    CHECK(definition::DdsImageSize(canada->achievementWin)->width == 128);
    CHECK(definition::DdsImageSize(canada->achievementWin)->height == 128);
    std::string decodeError;
    const auto  achievementImage = rerevved::retail_ui_art::DecodeDds(canada->achievementWin, &decodeError);
    REQUIRE(achievementImage);
    CHECK(achievementImage->width == 128);
    CHECK(achievementImage->height == 128);
    CHECK(achievementImage->rgba.size() == 128u * 128u * 4u);
    probe::LoadFromPackages({});
    CHECK(!probe::Enabled());
    CHECK(probe::LoadedPackageIds().empty());
    CHECK(bonus::RuleCount() == 5);
    CHECK(bonus::Current(0)->technologies.empty());
}

TEST_CASE("custom_civilization_limits_table", "[ctest][custom-civilization-probe]")
{
    const auto table = toml::parse_file((std::filesystem::path(REREVVED_CUSTOM_CIVILIZATIONS_DIR) / "limits.toml").string());
    CHECK(table["table_version"].value<int64_t>() == 1);
    CHECK(table["text"]["forbidden_characters"].value<std::string>() == "@%");
    CHECK(table["text"]["name_limit"].value<size_t>() == definition::kNameLimit);
    CHECK(table["text"]["line_limit"].value<size_t>() == definition::kLineLimit);
    CHECK(table["text"]["era_bonus_limit"].value<size_t>() == definition::kEraBonusLimit);
    CHECK(table["text"]["city_count"].value<size_t>() == definition::kCityCount);
    CHECK(table["files"]["size_limit"].value<size_t>() == definition::kFileSizeLimit);
    CHECK(table["files"]["icon"].value<std::string_view>() == definition::kIconFile);
    CHECK(table["files"]["leader"].value<std::string_view>() == definition::kLeaderFile);
    CHECK(table["files"]["leader_large"].value<std::string_view>() == definition::kLeaderLargeFile);
    CHECK(table["files"]["music"].value<std::string_view>() == definition::kMusicFile);
    CHECK(table["files"]["music_short"].value<std::string_view>() == definition::kMusicShortFile);
    CHECK(table["music"]["size_limit"].value<size_t>() == definition::kMusicSizeLimit);
    CHECK(table["images"]["small_side"].value<uint32_t>() == definition::kSmallImageSide);
    CHECK(table["images"]["large_height"].value<uint32_t>() == definition::kLargeImageHeight);
    CHECK(table["images"]["large_max_width"].value<uint32_t>() == definition::kLargeImageMaxWidth);
}

namespace
{

std::vector<definition::Loaded> loadedDefinitions(size_t count)
{
    std::vector<definition::Loaded> loaded;
    for (size_t slot = 0; slot < count; ++slot)
    {
        const std::string tag = "Slot" + std::to_string(slot);
        std::string       error;
        auto              parsed = definition::ParseDefinition(edited("+1 food from Forests", tag + " ancient"), error);
        REQUIRE(parsed);
        parsed->eraBonuses[3] = tag + " modern";
        loaded.push_back({ "package-" + std::to_string(slot), std::move(*parsed), "1.0.0" });
    }
    return loaded;
}

void checkRandomPortrait(rex::Runtime& runtime)
{
    auto*      memory = runtime.memory();
    const auto page   = memory->SystemHeapAlloc(4096);
    REQUIRE(page != 0);
    auto* bytes                      = memory->TranslateVirtual<char*>(page);
    auto  loaded                     = loadedDefinitions(1);
    loaded[0].definition.leaderSmall = { 1, 2, 3, 4 };
    definition::SetLoaded(std::move(loaded));
    PPCRegister id{}, sp{};
    id.s64             = probe::SlotCivilization(0);
    sp.u64             = page;
    const auto request = [&](std::string_view text)
    {
        PPCRegister name{};
        name.u64 = page + 128;
        std::memcpy(bytes + 128, text.data(), text.size());
        bytes[128 + text.size()] = 0;
        CivProbeRedirectPortrait(name);
        return name;
    };
    const auto loadPortrait = [&](std::string_view text)
    {
        auto name = request(text);
        REQUIRE(name.u32 == page + 128);
        PPCRegister data{};
        ApplyAssetFileOverride(sp, data, name);
        REQUIRE(data.u32 != 0);
    };
    UNSCOPED_INFO("a completed diplomacy thumbnail cannot redirect a later default portrait");
    CivProbeDiplomacyPanel(id);
    loadPortrait("LDR_17.dds");
    CHECK(request("LDR_default.dds").u32 == page + 128);

    UNSCOPED_INFO("Random stays native after reentry even when the panel thumbnail was cached");
    constexpr uint32_t network = rerevved::ai_civilizations::kNetworkGameByte;
    constexpr uint32_t start   = network & 0xFFFF0000u;
    auto*              heap    = memory->LookupHeap(start);
    REQUIRE((heap && heap->AllocFixed(start, 0x10000, 0x10000, rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit, rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite)));
    *memory->TranslateVirtual<uint8_t*>(network) = 0;
    PPCRegister rows{};
    rows.s64 = 17;
    CivProbeDiplomacyPanel(id);
    CivProbeSelectRows(rows);
    CHECK(rows.s32 == 18);
    CHECK(request("LDR_default.dds").u32 == page + 128);
    loadPortrait("LDR_alt17.dds");
    CHECK(request("LDR_default.dds").u32 == page + 128);

    UNSCOPED_INFO("the actual diplomacy fallback still redirects once");
    CivProbeDiplomacyPanel(id);
    const auto fallback = request("LDR_default.dds");
    CHECK(std::string_view(memory->TranslateVirtual<const char*>(fallback.u32)) == "LDR_civ17.dds");
    CHECK(request("LDR_default.dds").u32 == page + 128);
    definition::SetLoaded({});
    CivProbeSelectRows(rows);
}

std::string frameLabel(std::string_view text)
{
    return "symbol" + std::string(text) + '\0';
}

struct FrameGroup
{
    uint8_t shape;
    uint8_t bitmap;
    uint8_t placed;
};

FrameGroup frameGroup(const std::vector<uint8_t>& patched, std::string_view text)
{
    const std::string_view bytes(reinterpret_cast<const char*>(patched.data()), patched.size());
    const std::string      label = frameLabel(text);
    const size_t           at    = bytes.find(label);
    REQUIRE(at != std::string_view::npos);
    const size_t shape = at + label.size() + 2;
    return { patched[shape], patched[shape + 12], patched[shape + 14 + 2 + 3] };
}

size_t occurrences(std::string_view text, std::string_view needle)
{
    size_t count = 0;
    for (size_t at = text.find(needle); at != std::string_view::npos; at = text.find(needle, at + 1))
    {
        ++count;
    }
    return count;
}

} // namespace

TEST_CASE("custom_civilization_probe_mapping", "[ctest][custom-civilization-probe]")
{
    for (const uint32_t stride : { 1u, 2u, 4u, 16u })
    {
        UNSCOPED_INFO("stride " << stride);
        for (uint32_t row = 0; row <= 21; ++row)
        {
            const uint32_t expected = row >= 17 && row <= 19 ? 15 : row;
            CHECK(probe::AliasRowIndex(row * stride, stride) == expected * stride);
        }
    }
    UNSCOPED_INFO("offset inside the row is kept");
    CHECK(probe::AliasRowIndex(17 * 16 + 8, 16) == 15 * 16 + 8);
    CHECK(probe::AliasRowIndex(18 * 16 + 8, 16) == 15 * 16 + 8);
    CHECK(probe::AliasRowIndex(19 * 16 + 15, 16) == 15 * 16 + 15);
    CHECK(probe::AliasRowIndex(17 * 2 + 1, 2) == 15 * 2 + 1);
    CHECK(probe::AliasRowIndex(19 * 2 + 1, 2) == 15 * 2 + 1);
    CHECK(probe::AliasRowIndex(0xFFFFFFFFu, 4) == 0xFFFFFFFFu);
    CHECK(probe::AliasRowIndex(68, 0) == 68);

    UNSCOPED_INFO("the custom range, loaded or not");
    for (int32_t id = -1; id <= 21; ++id)
    {
        CHECK(probe::IsCustomCivilization(id) == (id >= 17 && id <= 19));
    }
    for (int32_t id = -1; id <= 21; ++id)
    {
        CHECK(probe::StandInCivilization(id) == (id >= 17 && id <= 19 ? 7 : id));
    }

    UNSCOPED_INFO("loader counts: civilization, ruler and city names");
    CHECK(probe::RaisedNameTableCount(257) == 320);
    CHECK(probe::RaisedNameTableCount(17) == 20);
    for (const int32_t other : { 0, 16, 18, 20, 48, 66, 128, 256, 288, 320 })
    {
        CHECK(probe::RaisedNameTableCount(other) == other);
    }
    for (const auto& site : kCountSites)
    {
        PPCRegister cities = registerWith(257);
        site.hook(cities);
        CHECK(cities.s64 == 320);
        PPCRegister civilizations = registerWith(17);
        site.hook(civilizations);
        CHECK(civilizations.s64 == 20);
    }

    UNSCOPED_INFO("loader count: unit names, 8 for each civilization");
    CHECK(probe::RaisedUnitNameCount(128) == 160);
    CHECK(probe::RaisedUnitNameCount(160) >= (probe::kFirstCustomCivilization + probe::kCustomCivilizationCount) * static_cast<int32_t>(probe::kUnitNamesPerCiv));
    for (const int32_t other : { 0, 17, 48, 66, 144, 257 })
    {
        CHECK(probe::RaisedUnitNameCount(other) == other);
    }
    PPCRegister unitNames = registerWith(128);
    CivProbeUnitNameCount(unitNames);
    CHECK(unitNames.s64 == 160);

    UNSCOPED_INFO("unique unit name record: the first civilization with one owns it");
    auto withUnits = loadedDefinitions(3);
    for (const size_t slot : { size_t{ 1 }, size_t{ 2 } })
    {
        withUnits[slot].definition.uniqueUnit = definition::UniqueUnit{ 10 + static_cast<int32_t>(slot), "U", "U Army" };
    }
    definition::SetLoaded(std::move(withUnits));
    const int32_t owner = probe::SlotCivilization(1);
    CHECK(probe::UniqueUnitOwner() == owner);
    CHECK(probe::UniqueUnitNameRecord(owner, 11) == probe::kUniqueUnitNameRecord);
    CHECK(!probe::UniqueUnitNameRecord(owner, 10));
    CHECK(!probe::UniqueUnitNameRecord(probe::SlotCivilization(0), 11));
    CHECK(!probe::UniqueUnitNameRecord(probe::SlotCivilization(2), 12));
    CHECK(!probe::UniqueUnitNameRecord(11, 11));
    definition::SetLoaded({});
    CHECK(probe::UniqueUnitOwner() == -1);
    CHECK(!probe::UniqueUnitNameRecord(owner, 11));
    CHECK(probe::kUniqueUnitNameRecord + probe::kArmyNameOffset == 88);

    UNSCOPED_INFO("served file names");
    CHECK(probe::ArtText(0) == "civ17");
    CHECK(probe::ArtText(2) == "civ19");
    CHECK(probe::IconExportName(1) == "CIV_civ18");
    CHECK(probe::IconFileName(2) == "CIV_civ19.dds");
    CHECK(probe::LeaderPortraitName(0, false) == "LDR_civ17.dds");
    CHECK(probe::LeaderPortraitName(1, true) == "LDR_Lrg_civ18.dds");
    for (size_t slot = 0; slot < 3; ++slot)
    {
        CHECK(probe::IconFileSlot(probe::IconFileName(slot)) == slot);
        for (const bool large : { false, true })
        {
            const auto portrait = probe::LeaderPortraitFile(probe::LeaderPortraitName(slot, large));
            REQUIRE(portrait);
            CHECK(portrait->slot == slot);
            CHECK(portrait->large == large);
            CHECK(probe::LeaderPortraitName(slot, large).size() < probe::kMovieNameBufferSize);
        }
        CHECK(probe::IconFileName(slot).size() < probe::kMovieNameBufferSize);
        CHECK(probe::LeaderPortraitName(slot, false).size() < probe::kPortraitNameBufferSize);
    }
    CHECK(probe::IconFileSlot("cIv_CIV17.dDs") == 0);
    CHECK(probe::IconFileSlot("civ_civ18.DDS") == 1);
    CHECK(probe::IconFileSlot("CIV_CIV19.dds") == 2);
    for (const std::string_view other : { "CIV_civ16.dds", "CIV_civ20.dds", "CIV_civ17x.dds", "CIV_civ17.dds2", "CIV_civ1.dds", "CIV_Canada.dds", "CIV_Random.dds", "civ17.dds", "" })
    {
        UNSCOPED_INFO(other);
        CHECK(!probe::IconFileSlot(other));
    }
    CHECK(probe::LeaderPortraitFile("ldr_CIV17.dds")->slot == 0);
    CHECK(!probe::LeaderPortraitFile("ldr_CIV17.dds")->large);
    CHECK(probe::LeaderPortraitFile("LDR_Lrg_CIV18.DDS")->slot == 1);
    CHECK(probe::LeaderPortraitFile("LDR_Lrg_CIV18.DDS")->large);
    CHECK(probe::LeaderPortraitFile("ldr_lrg_civ19.dds")->slot == 2);
    UNSCOPED_INFO("the number form is the small portrait of the slot, or the large one with Lrg_");
    CHECK(probe::NumberedLeaderPortraitName(0) == "LDR_17.dds");
    CHECK(probe::NumberedLeaderPortraitName(2) == "LDR_19.dds");
    CHECK(probe::NumberedLeaderPortraitName(0, true) == "LDR_Lrg_17.dds");
    for (size_t slot = 0; slot < 3; ++slot)
    {
        for (const bool large : { false, true })
        {
            const auto portrait = probe::LeaderPortraitFile(probe::NumberedLeaderPortraitName(slot, large));
            REQUIRE(portrait);
            CHECK(portrait->slot == slot);
            CHECK(portrait->large == large);
            CHECK(probe::NumberedLeaderPortraitName(slot, large).size() < probe::kMovieNameBufferSize);
        }
    }
    CHECK(probe::LeaderPortraitFile("ldr_18.DDS")->slot == 1);
    CHECK(probe::LeaderPortraitFile("ldr_LRG_19.DDS")->slot == 2);
    CHECK(probe::LeaderPortraitFile("ldr_LRG_19.DDS")->large);
    for (const std::string_view other : { "LDR_16.dds", "LDR_20.dds", "LDR_7.dds", "LDR_170.dds", "LDR_Lrg_16.dds", "LDR_Lrg_20.dds", "LDR_Lrg_170.dds", "LDR_Lrg_17.dds2", "LDR_17.dds2", "17.dds" })
    {
        UNSCOPED_INFO(other);
        CHECK(!probe::LeaderPortraitFile(other));
    }
    for (const std::string_view other : { "LDR_civ16.dds", "LDR_Lrg_civ20.dds", "LDR_civ17x.dds", "LDR_Lrg_civ17.dds2", "LDR_Lrg_america.dds", "LDR_macdonald.dds", "LDR_default.dds", "" })
    {
        UNSCOPED_INFO(other);
        CHECK(!probe::LeaderPortraitFile(other));
    }
    CHECK(probe::IsProbePortraitFile("ldr_default.dds"));
    CHECK(!probe::IsProbePortraitFile("LDR_barbarian.dds"));
    CHECK(probe::kProbePortraitFileName.size() < probe::kPortraitNameBufferSize);

    UNSCOPED_INFO("era ability cells of the custom IDs move to rows of their own");
    CHECK(probe::EraRowIndex(17 * 16 + 8, 0x40001000) == 0x40001000u - 0x82F6F950u + 8);
    CHECK(probe::EraRowIndex(18 * 16 + 8, 0x40001000) == 0x40001000u + 16 - 0x82F6F950u + 8);
    CHECK(probe::EraRowIndex(19 * 16 + 8, 0x40001000) == 0x40001000u + 32 - 0x82F6F950u + 8);
    CHECK(probe::kEraAbilityTable + probe::EraRowIndex(17 * 16 + 12, 0x90000040) == 0x9000004Cu);
    CHECK(probe::kEraAbilityTable + probe::EraRowIndex(19 * 16 + 12, 0x90000040) == 0x9000006Cu);
    for (const uint32_t row : { 0u, 15u, 16u, 20u })
    {
        CHECK(probe::EraRowIndex(row * 16 + 8, 0x40001000) == row * 16 + 8);
    }
    CHECK(probe::EraRowIndex(17 * 16, 0) == 17 * 16);
    CHECK(probe::EraRowIndex(19 * 16, 0) == 19 * 16);

    UNSCOPED_INFO("ability text replaces the token for the probe abilities of loaded slots only");
    CHECK(probe::ProbeAbilitySlot(199) == -1);
    CHECK(probe::ProbeAbilitySlot(200) == 0);
    CHECK(probe::ProbeAbilitySlot(203) == 0);
    CHECK(probe::ProbeAbilitySlot(204) == 1);
    CHECK(probe::ProbeAbilitySlot(208) == 2);
    CHECK(probe::ProbeAbilitySlot(211) == 2);
    CHECK(probe::ProbeAbilitySlot(212) == -1);
    CHECK(probe::ProbeAbilitySlot(61) == -1);
    definition::SetLoaded(loadedDefinitions(3));
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 200) == "Slot0 ancient");
    CHECK(probe::ProbeAbilityTemplate("Era Bonus: @LBTEXT", 203) == "Era Bonus: Slot0 modern");
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT, @NUM", 201) == "1/2 cost Market, @NUM");
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 204) == "Slot1 ancient");
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 207) == "Slot1 modern");
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 209) == "1/2 cost Market");
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 208) == "Slot2 ancient");
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 211) == "Slot2 modern");
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 61).empty());
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 212).empty());
    CHECK(probe::ProbeAbilityTemplate("@CIVNAME", 200).empty());
    definition::SetLoaded(loadedDefinitions(2));
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 207) == "Slot1 modern");
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 208).empty());
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 211).empty());
    definition::SetLoaded({});
    CHECK(probe::ProbeAbilityTemplate("@LBTEXT", 200).empty());

    UNSCOPED_INFO("movie names");
    CHECK(probe::ProbeMovieFromName("GFX_CivIcon.swf") == probe::ProbeMovie::Icon);
    CHECK(probe::ProbeMovieFromName("ui\\gfx_civicon.gfx") == probe::ProbeMovie::Icon);
    CHECK(probe::ProbeMovieFromName("gfx_chooseciv.gfx") == probe::ProbeMovie::Selection);
    CHECK(probe::ProbeMovieFromName("gfx_civicons.gfx") == probe::ProbeMovie::None);
    for (const std::string_view movie : probe::kLeaderThumbnailMovies)
    {
        CHECK(probe::ProbeMovieFromName(std::string(movie) + ".gfx") == probe::ProbeMovie::LeaderThumbnail);
        CHECK(probe::ProbeMovieFromName("Common\\" + std::string(movie) + ".GFX") == probe::ProbeMovie::LeaderThumbnail);
        CHECK(probe::ProbeMovieFromName(std::string(movie) + "2.gfx") == probe::ProbeMovie::None);
    }
    CHECK(probe::ProbeMovieFromName("GFX_WhosWinning.gfx") == probe::ProbeMovie::LeaderThumbnail);
    CHECK(probe::ProbeMovieFromName("GFX_StagingScreen.gfx") == probe::ProbeMovie::Staging);
    CHECK(probe::ProbeMovieFromName("ui\\gfx_stagingscreen.gfx") == probe::ProbeMovie::Staging);
    CHECK(probe::ProbeMovieFromName("gfx_stagingscreen2.gfx") == probe::ProbeMovie::None);
    CHECK(probe::ProbeMovieFromName("CIV_civ17.dds") == probe::ProbeMovie::None);

    std::vector<uint8_t> originalIcon;
    UNSCOPED_INFO("icon movie gains one image per slot and the frames that name them");
    {
        // 13-bit bounds field, three frames, one image, a script, frame 17, end tag.
        const std::vector<uint8_t> movie = {
            'G',
            'F',
            'X',
            8,
            84,
            0,
            0,
            0,
            0x68,
            0,
            0x14,
            0,
            0,
            5,
            0,
            0,
            0,
            0x1E,
            3,
            0,
            0x50,
            0xFA,
            4,
            0,
            0x0E,
            0,
            0x80,
            0,
            0x80,
            0,
            1,
            'R',
            5,
            'R',
            '.',
            'd',
            'd',
            's',
            0x02,
            0x03,
            7,
            0,
            0x40,
            0x00,
            0xC9,
            0x0A,
            's',
            'y',
            'm',
            'b',
            'o',
            'l',
            '1',
            '7',
            0,
            0x8E,
            0x00,
            0x25,
            0,
            0x68,
            0,
            0x14,
            0,
            0,
            5,
            0,
            0,
            1,
            0x41,
            4,
            0,
            0x85,
            0x06,
            3,
            2,
            0,
            0x25,
            0,
            0x40,
            0x00,
            0x40,
            0x00,
            0x00,
            0x00,
        };
        REQUIRE(movie.size() == 84);
        originalIcon = movie;
        CHECK(probe::PatchIconMovie(movie, 0).empty());
        CHECK(probe::PatchIconMovie(movie, 4).empty());

        // An image is 50 bytes with its export. A frame group is 27 bytes plus its
        // label: 38 for symbol99 and symbol<ID>, 41 for each named art key.
        constexpr size_t kExpectedSize[] = { 0, 84 + 100 + 38 + 82, 84 + 200 + 38 * 2 + 82 * 2, 84 + 300 + 38 * 3 + 82 * 3 };
        for (size_t slots = 1; slots <= 3; ++slots)
        {
            INFO("slots " << slots);
            const std::vector<uint8_t> patched = probe::PatchIconMovie(movie, slots);
            REQUIRE(patched.size() == kExpectedSize[slots]);
            CHECK(static_cast<size_t>(patched[4] + 256 * patched[5]) == patched.size());
            CHECK(static_cast<size_t>(patched[18]) == 3 + 2 * 3 * slots);
            const std::string_view text(reinterpret_cast<const char*>(patched.data()), patched.size());
            CHECK(occurrences(text, ".dds") == 1 + 2 * slots);
            for (size_t slot = 0; slot < slots; ++slot)
            {
                CHECK(occurrences(text, probe::IconFileName(slot)) == 1);
                CHECK(occurrences(text, probe::IconExportName(slot)) == 3);
            }
            CHECK(occurrences(text, probe::IconFileName(slots)) == 0);
            CHECK(text.find("CIV_civ17.dds") == 59);

            const FrameGroup first = frameGroup(patched, "17");
            CHECK(first.shape == 0x25);
            CHECK(first.bitmap == 0x26);
            uint8_t    nextShape = static_cast<uint8_t>(0x26 + 2 * slots);
            const auto random    = frameGroup(patched, "99");
            CHECK(random.shape == nextShape);
            CHECK(random.bitmap == 4);
            CHECK(random.placed == nextShape);
            ++nextShape;
            for (size_t slot = 1; slot < slots; ++slot)
            {
                const auto group = frameGroup(patched, std::to_string(17 + slot));
                CHECK(group.shape == nextShape);
                CHECK(group.bitmap == static_cast<uint8_t>(0x26 + slot));
                CHECK(group.placed == nextShape);
                ++nextShape;
            }
            for (size_t slot = 0; slot < slots; ++slot)
            {
                const auto group = frameGroup(patched, probe::ArtText(slot));
                CHECK(group.shape == nextShape);
                CHECK(group.bitmap == static_cast<uint8_t>(0x26 + slot));
                CHECK(group.placed == nextShape);
                ++nextShape;
            }
            for (size_t slot = 0; slot < slots; ++slot)
            {
                const std::string key = "alt" + std::to_string(17 + slot);
                CHECK(occurrences(text, "CIV_" + key + ".dds") == 1);
                CHECK(occurrences(text, "CIV_" + key) == 3);
                const auto group = frameGroup(patched, key);
                CHECK(group.shape == nextShape);
                CHECK(group.bitmap == static_cast<uint8_t>(0x26 + slots + slot));
                CHECK(group.placed == nextShape);
                ++nextShape;
            }
            CHECK(occurrences(text, frameLabel("18")) == (slots >= 2 ? 1u : 0u));
            CHECK(occurrences(text, frameLabel("19")) == (slots >= 3 ? 1u : 0u));
            CHECK(patched[patched.size() - 2] == 0);
        }
        CHECK(probe::PatchIconMovie(std::span<const uint8_t>(movie).first(60), 1).empty());
    }

    UNSCOPED_INFO("selection movie is patched whole or not at all");
    {
        const std::string pool("barbarian\0-1\00017\0", 16);
        const auto        bytesOf = [](std::initializer_list<uint8_t> list)
        {
            return std::vector<uint8_t>(list);
        };
        // Compares register 0 with 0x6B; the push before the jump stores it in register 1.
        const auto compare = [&](uint8_t constant)
        {
            return bytesOf({ 0x96, 0x04, 0x00, 0x04, 0x00, 0x08, constant, 0x66, 0x9D, 0x02, 0x00 });
        };
        const std::vector<uint8_t> store = bytesOf({ 0x96, 0x02, 0x00, 0x08, 0x6B, 0x87, 0x01, 0x00, 0x01, 0x17 });
        const std::vector<uint8_t> jump  = bytesOf({ 0x99, 0x02, 0x00, 0x20, 0x00, 0x96, 0x02, 0x00, 0x08, 0x71, 0x87, 0x01, 0x00, 0x01, 0x17, 0x96, 0x07, 0x00, 0x08 });
        // England's position stores (380, 3) and its jump to the return come first.
        const std::vector<uint8_t> place     = bytesOf({ 0x96, 0x07, 0x00, 0x08, 0x04, 0x07, 0x7C, 0x01, 0x00, 0x00, 0x1D, 0x96, 0x07, 0x00, 0x08, 0x05, 0x07, 0x03, 0x00, 0x00, 0x00, 0x1D, 0x99, 0x02, 0x00, 0x2F, 0x00 });
        std::vector<uint8_t>       storeJump = place;
        storeJump.insert(storeJump.end(), store.begin(), store.end());
        storeJump.insert(storeJump.end(), jump.begin(), jump.end());
        // Thumbnail copy: constant 0x65, jump 10 over the fallback store, push r1, return.
        const std::vector<uint8_t> thumbnail = bytesOf({ 0x96, 0x02, 0x00, 0x08, 0x65, 0x87, 0x01, 0x00, 0x01, 0x17, 0x99, 0x02, 0x00, 0x0A, 0x00, 0x96, 0x02, 0x00, 0x08, 0x6A, 0x87, 0x01, 0x00, 0x01, 0x17, 0x96, 0x02, 0x00, 0x04, 0x01, 0x3E });
        const auto                 build     = [&](std::initializer_list<std::vector<uint8_t>> parts, bool withPool = true)
        {
            std::vector<uint8_t> movie;
            if (withPool)
            {
                movie.assign(pool.begin(), pool.end());
            }
            for (const auto& part : parts)
            {
                movie.insert(movie.end(), { 0x00, 0x00 });
                movie.insert(movie.end(), part.begin(), part.end());
            }
            return movie;
        };
        const auto untouched = [](std::vector<uint8_t> movie)
        {
            const std::vector<uint8_t> before = movie;
            CHECK(probe::PatchSelectionMovie(movie) == 0);
            CHECK(movie == before);
        };

        std::vector<uint8_t> movie       = build({ compare(0x65), thumbnail, compare(0x6B), storeJump });
        const size_t         thumbCmpAt  = pool.size() + 2;
        const size_t         thumbPushAt = thumbCmpAt + 11 + 2;
        const size_t         cmpAt       = thumbPushAt + thumbnail.size() + 2;
        const size_t         pushAt      = cmpAt + 11 + 2 + place.size();
        const size_t         jumpAt      = pushAt + 10;
        constexpr char       loadClip[]  = "iconTarget\0different\0iconTarget\0GFX_CivIcon.swf\0loadClip";
        movie.insert(movie.end(), std::begin(loadClip), std::end(loadClip));
        const auto original = movie;
        CHECK(probe::PatchSelectionMovie(movie) == 6);
        {
            UNSCOPED_INFO("reopening selection supplies the patched copy even with no retail file for the new name");
            rex::Runtime runtime(std::filesystem::path{});
            REQUIRE(runtime.Setup(rex::RuntimeConfig{ .kernel_init = rex::kernel::InitializeKernel, .tool_mode = true }) == 0);
            auto*          memory = runtime.memory();
            const uint32_t page   = memory->SystemHeapAlloc(4096);
            REQUIRE(page != 0);
            auto*       bytes = memory->TranslateVirtual<uint8_t*>(page);
            PPCRegister sp{}, file{}, data{};
            sp.u64   = page;
            file.u64 = page + 128;
            data.u64 = page + 256;
            std::memcpy(bytes + 128, "GFX_ChooseCiv.gfx", sizeof("GFX_ChooseCiv.gfx"));
            rex::memory::store_and_swap<uint32_t>(bytes + 252, static_cast<uint32_t>(original.size()));
            std::memcpy(bytes + 256, original.data(), original.size());
            definition::SetLoaded(loadedDefinitions(1));
            ApplyAssetFileOverride(sp, data, file);
            REQUIRE(probe::SelectionMoviePatched());
            CHECK(std::memcmp(bytes + 256, movie.data(), movie.size()) == 0);
            const auto early = probe::SelectionMovieCopyName("GFX_ChooseCiv.gfx", 2);
            std::memcpy(bytes + 128, early.c_str(), early.size() + 1);
            data.u64 = 0;
            ApplyAssetFileOverride(sp, data, file);
            REQUIRE(data.u32 > 4);
            const auto* fallback = memory->TranslateVirtual<const uint8_t*>(data.u32);
            CHECK(std::memcmp(fallback, movie.data(), movie.size()) == 0);
            const auto expectedIcon = probe::PatchIconMovie(originalIcon, 1);
            REQUIRE(!expectedIcon.empty());
            std::memcpy(bytes + 128, "GFX_CivIcon.gfx", sizeof("GFX_CivIcon.gfx"));
            data.u64 = page + 1024;
            rex::memory::store_and_swap<uint32_t>(bytes + 1020, static_cast<uint32_t>(originalIcon.size()));
            std::memcpy(bytes + 1024, originalIcon.data(), originalIcon.size());
            ApplyAssetFileOverride(sp, data, file);
            REQUIRE(data.u32 != page + 1024);
            const auto           iconPointer = data.u32;
            const uint8_t*       retained    = nullptr;
            std::vector<uint8_t> saved;
            for (uint32_t screen : { 2u, 3u, 12u })
            {
                const auto alias = probe::SelectionMovieCopyName("GFX_ChooseCiv.gfx", screen);
                std::memcpy(bytes + 128, alias.c_str(), alias.size() + 1);
                data.u64 = 0;
                rex::memory::store_and_swap<uint32_t>(bytes + 84, 0);
                ApplyAssetFileOverride(sp, data, file);
                REQUIRE(data.u32 > 4);
                CHECK(data.u32 == rex::memory::load_and_swap<uint32_t>(bytes + 84));
                auto* served = memory->TranslateVirtual<uint8_t*>(data.u32);
                CHECK(rex::memory::load_and_swap<uint32_t>(served - 4) == movie.size());
                const auto stem     = screen == 3 ? "GFX_RRFlag3" : "GFX_RRFlag2";
                auto       expected = movie;
                const auto offset   = movie.size() - sizeof(loadClip) + sizeof("iconTarget\0different\0iconTarget");
                std::memcpy(expected.data() + offset, stem, std::strlen(stem));
                REQUIRE(std::memcmp(served, expected.data(), expected.size()) == 0);
                if (screen == 2)
                {
                    retained = served;
                    saved    = expected;
                }
                REQUIRE(retained);
                CHECK(std::memcmp(retained, saved.data(), saved.size()) == 0);
                CHECK(std::memcmp(fallback, movie.data(), movie.size()) == 0);
                if (screen == 12)
                {
                    CHECK(served == retained);
                }
                const auto iconName = std::string(stem) + ".gfx";
                std::memcpy(bytes + 128, iconName.c_str(), iconName.size() + 1);
                data.u64 = 0;
                rex::memory::store_and_swap<uint32_t>(bytes + 84, 0);
                ApplyAssetFileOverride(sp, data, file);
                REQUIRE(data.u32 == iconPointer);
                CHECK(data.u32 == rex::memory::load_and_swap<uint32_t>(bytes + 84));
                const auto* iconBytes = memory->TranslateVirtual<uint8_t*>(data.u32);
                REQUIRE(rex::memory::load_and_swap<uint32_t>(iconBytes - 4) == expectedIcon.size());
                CHECK(std::memcmp(iconBytes, expectedIcon.data(), expectedIcon.size()) == 0);
            }
            checkRandomPortrait(runtime);
        }
        CHECK(movie[thumbCmpAt + 7] == 0x68);
        CHECK(std::vector<uint8_t>(movie.begin() + thumbPushAt, movie.begin() + thumbPushAt + 15) ==
              bytesOf({ 0x96, 0x02, 0x00, 0x04, 0x00, 0x87, 0x01, 0x00, 0x01, 0x17, 0x99, 0x02, 0x00, 0x0A, 0x00 }));
        CHECK(std::string_view(reinterpret_cast<const char*>(movie.data()), 9) == probe::kSelectionReplacementEntry);
        CHECK(std::string_view(reinterpret_cast<const char*>(movie.data()) + 13, 2) == probe::kSelectionRandomMoved);
        CHECK(movie[jumpAt + 3] == 0xD6);
        CHECK(movie[jumpAt + 4] == 0xFF);
        CHECK(movie[cmpAt + 7] == 0x68);
        CHECK(std::vector<uint8_t>(movie.begin() + pushAt, movie.begin() + pushAt + 10) == bytesOf({ 0x96, 0x02, 0x00, 0x04, 0x00, 0x87, 0x01, 0x00, 0x01, 0x17 }));
        CHECK(probe::PatchSelectionMovie(movie) == 0);

        UNSCOPED_INFO("every pool match is renamed");
        movie = build({ compare(0x65), thumbnail, compare(0x6B), storeJump });
        movie.insert(movie.end(), pool.begin(), pool.end());
        CHECK(probe::PatchSelectionMovie(movie) == 7);
        CHECK(std::string_view(reinterpret_cast<const char*>(movie.data()) + movie.size() - pool.size(), 9) == probe::kSelectionReplacementEntry);

        UNSCOPED_INFO("a movie missing any one place is left alone");
        untouched(build({ compare(0x65), thumbnail, storeJump }));
        untouched(build({ compare(0x65), thumbnail, compare(0x6C), storeJump }));
        untouched(build({ compare(0x65), thumbnail, compare(0x6B), compare(0x6B), storeJump }));
        untouched(build({ compare(0x65), thumbnail, compare(0x6B), jump }));
        std::vector<uint8_t> lower = storeJump;
        lower[17]                  = 0x2F;
        untouched(build({ compare(0x65), thumbnail, compare(0x6B), lower }));
        std::vector<uint8_t> noPlace = store;
        noPlace.insert(noPlace.end(), jump.begin(), jump.end());
        untouched(build({ compare(0x65), thumbnail, compare(0x6B), noPlace }));
        untouched(build({ compare(0x65), thumbnail, compare(0x6B), storeJump }, false));
        untouched(build({ compare(0x65), thumbnail, compare(0x6B), storeJump, storeJump }));
        untouched(build({ compare(0x6B), storeJump }));
        untouched(build({ compare(0x65), thumbnail, thumbnail, compare(0x6B), storeJump }));
        untouched(build({ thumbnail, compare(0x6B), storeJump }));
        untouched(build({ thumbnail, compare(0x65), compare(0x6B), storeJump }));
        untouched(build({}));
        untouched(std::vector<uint8_t>(pool.begin(), pool.end()));
        untouched(build({ { 0x99, 0x02, 0x00, 0x20, 0x00, 0x96, 0x02, 0x00, 0x08, 0x71, 0x17 } }));
    }

    UNSCOPED_INFO("selection rows map to slots");
    {
        // Rows 16 to 18 are slots 0 to 2; 19 is Random. All are sent as 16.
        for (int32_t row = 0; row <= 21; ++row)
        {
            const auto choice = probe::MapSelectionRow(row, 16, 3);
            CHECK(choice.row == (row >= 16 && row <= 19 ? 16 : row));
            CHECK(choice.slot == (row >= 16 && row <= 18 ? row - 16 : -1));
        }
        const auto single = probe::MapSelectionRow(17, 16, 1);
        CHECK(single.row == 16);
        CHECK(single.slot == -1);
        CHECK(probe::MapSelectionRow(16, 16, 1).slot == 0);
        CHECK(probe::MapSelectionRow(16, -1, 1).row == 16);
        CHECK(probe::MapSelectionRow(16, -1, 1).slot == -1);
        CHECK(probe::MapSelectionRow(16, 16, 0).slot == -1);
        CHECK(probe::MapSelectionRow(17, 16, 0).row == 17);
    }

    UNSCOPED_INFO("selection slot paths");
    CHECK(probe::SelectionSlotIndex("this.slotData16") == 16);
    CHECK(probe::SelectionSlotIndex("slotData0") == 0);
    CHECK(probe::SelectionSlotIndex("this.slotData") == -1);
    CHECK(probe::SelectionSlotIndex("this.theActiveArray") == -1);
    CHECK(probe::SelectionSlotIndex("this.other7") == -1);

    UNSCOPED_INFO("assignment needs exactly one local human outside a network game");
    CHECK(probe::ShouldAssignLocalHuman(1, false));
    CHECK(!probe::ShouldAssignLocalHuman(1, true));
    for (const uint32_t mask : { 0u, 2u, 3u, 0x81u })
    {
        CHECK(!probe::ShouldAssignLocalHuman(mask, false));
    }

    UNSCOPED_INFO("win history is skipped from the Barbarian ID upward");
    CHECK(!probe::ShouldSkipWinHistory(-1));
    CHECK(!probe::ShouldSkipWinHistory(0));
    CHECK(!probe::ShouldSkipWinHistory(15));
    CHECK(probe::ShouldSkipWinHistory(16));
    CHECK(probe::ShouldSkipWinHistory(17));
    CHECK(probe::ShouldSkipWinHistory(19));
}

TEST_CASE("custom_civilization_probe_off_keeps_registers", "[ctest][custom-civilization-probe]")
{
    definition::SetLoaded({});
    REQUIRE(!probe::Enabled());

    for (const auto& site : kAliasSites)
    {
        UNSCOPED_INFO("alias site 0x" << std::hex << site.address);
        for (const uint64_t value : { uint64_t{ 17 } * site.stride, uint64_t{ 18 } * site.stride, uint64_t{ 19 } * site.stride, uint64_t{ 15 } * site.stride, uint64_t{ 0 }, uint64_t{ 0x1FFFFFFFFull } })
        {
            PPCRegister reg = registerWith(value);
            site.hook(reg);
            CHECK(reg.u64 == value);
        }
    }
    for (const auto& site : kCountSites)
    {
        UNSCOPED_INFO("count site 0x" << std::hex << site.address);
        for (const int64_t value : { 257, 17, 128 })
        {
            PPCRegister reg = registerWith(static_cast<uint64_t>(value));
            site.hook(reg);
            CHECK(reg.s64 == probe::RaisedNameTableCount(static_cast<int32_t>(value)));
        }
    }
    for (const auto& site : kSkipSites)
    {
        UNSCOPED_INFO("skip site 0x" << std::hex << site.address);
        for (const int64_t value : { 15, 16, 17, 19 })
        {
            PPCRegister reg = registerWith(static_cast<uint64_t>(value));
            CHECK(!site.hook(reg));
            CHECK(reg.s64 == value);
        }
    }

    for (const auto& site : kStandInSites)
    {
        UNSCOPED_INFO("stand-in site 0x" << std::hex << site.address);
        for (const int64_t civilization : { 17, 18, 19 })
        {
            PPCRegister reg = registerWith(static_cast<uint64_t>(civilization));
            site.hook(reg);
            CHECK(reg.s64 == civilization);
        }
    }

    UNSCOPED_INFO("no guest memory is needed with the probe off");
    CivProbeAssignHuman();
    for (const int64_t candidate : { 0, 7, 15 })
    {
        PPCRegister player   = registerWith(1);
        PPCRegister civ      = registerWith(static_cast<uint64_t>(candidate));
        PPCRegister lcgState = registerWith(0xFFFF0000);
        CivProbeAssignAi(player, civ, lcgState);
        CHECK(civ.s64 == candidate);
    }
}

TEST_CASE("custom_civilization_probe_on_rewrites_only_custom_ids", "[ctest][custom-civilization-probe]")
{
    definition::SetLoaded(loadedDefinitions(3));
    REQUIRE(probe::Enabled());

    for (const auto& site : kAliasSites)
    {
        UNSCOPED_INFO("alias site 0x" << std::hex << site.address);
        for (uint32_t row = 0; row <= 16; ++row)
        {
            PPCRegister reg = registerWith(uint64_t{ row } * site.stride);
            site.hook(reg);
            CHECK(reg.u64 == uint64_t{ row } * site.stride);
        }
        for (const uint32_t row : { 17u, 18u, 19u })
        {
            PPCRegister english = registerWith(uint64_t{ row } * site.stride);
            site.hook(english);
            CHECK(english.u64 == uint64_t{ 15 } * site.stride);
        }
        PPCRegister beyond = registerWith(uint64_t{ 20 } * site.stride);
        site.hook(beyond);
        CHECK(beyond.u64 == uint64_t{ 20 } * site.stride);
    }
    for (const auto& site : kCountSites)
    {
        UNSCOPED_INFO("count site 0x" << std::hex << site.address);
        PPCRegister names = registerWith(257);
        site.hook(names);
        CHECK(names.s64 == 320);
        PPCRegister small = registerWith(17);
        site.hook(small);
        CHECK(small.s64 == 20);
        PPCRegister other = registerWith(128);
        site.hook(other);
        CHECK(other.s64 == 128);
    }
    for (const auto& site : kStandInSites)
    {
        UNSCOPED_INFO("stand-in site 0x" << std::hex << site.address);
        for (const int64_t civilization : { -1, 0, 7, 15, 16, 20 })
        {
            PPCRegister reg = registerWith(static_cast<uint64_t>(civilization));
            site.hook(reg);
            CHECK(reg.s64 == civilization);
        }
        for (const int64_t civilization : { 17, 18, 19 })
        {
            PPCRegister custom = registerWith(static_cast<uint64_t>(civilization));
            site.hook(custom);
            CHECK(custom.s64 == 7);
        }
    }
    for (const auto& site : kSkipSites)
    {
        UNSCOPED_INFO("skip site 0x" << std::hex << site.address);
        for (const int64_t civilization : { 0, 15 })
        {
            PPCRegister reg = registerWith(static_cast<uint64_t>(civilization));
            CHECK(!site.hook(reg));
            CHECK(reg.s64 == civilization);
        }
        for (const int64_t civilization : { 16, 17, 18, 19 })
        {
            PPCRegister reg = registerWith(static_cast<uint64_t>(civilization));
            CHECK(site.hook(reg));
            CHECK(reg.s64 == civilization);
        }
    }
    definition::SetLoaded({});
}

namespace
{

constexpr uint32_t kOneHuman = 1;

probe::AiDraw aiDraw(int32_t player, std::span<const int32_t> slots, size_t loaded = 3)
{
    return { player, 5, kOneHuman, false, false, 0, loaded, slots };
}

std::vector<int32_t> eligibleFor(const probe::AiDraw& draw)
{
    std::array<int32_t, probe::kCustomCivilizationCount> ids{};
    const size_t                                         count = probe::EligibleAiCivilizations(draw, ids);
    return { ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(count) };
}

} // namespace

TEST_CASE("custom_civilization_ai_eligibility", "[ctest][custom-civilization-probe]")
{
    const std::array<int32_t, 8> fresh = { 4, -1, -1, -1, -1, -1, -1, -1 };
    CHECK(eligibleFor(aiDraw(1, fresh)) == std::vector<int32_t>{ 17, 18, 19 });
    CHECK(eligibleFor(aiDraw(1, fresh, 2)) == std::vector<int32_t>{ 17, 18 });
    CHECK(eligibleFor(aiDraw(1, fresh, 0)).empty());

    UNSCOPED_INFO("a lower-numbered slot or a human slot keeps its ID to itself");
    const std::array<int32_t, 8> lower = { 4, 18, 3, -1, -1, -1, -1, -1 };
    CHECK(eligibleFor(aiDraw(3, lower)) == std::vector<int32_t>{ 17, 19 });
    CHECK(eligibleFor(aiDraw(1, lower)) == std::vector<int32_t>{ 17, 18, 19 });
    const std::array<int32_t, 8> humanCustom = { 17, -1, -1, -1, -1, -1, -1, -1 };
    CHECK(eligibleFor(aiDraw(1, humanCustom)) == std::vector<int32_t>{ 18, 19 });
    const std::array<int32_t, 8> humanLater = { 4, 19, -1, 17, -1, -1, -1, -1 };
    auto                         laterHuman = aiDraw(1, humanLater);
    laterHuman.humanMask                    = 1u << 3;
    CHECK(eligibleFor(laterHuman) == std::vector<int32_t>{ 18, 19 });
    laterHuman.humanMask = 0;
    CHECK(eligibleFor(laterHuman).empty());
    UNSCOPED_INFO("a later AI slot does not matter");
    const std::array<int32_t, 8> laterAi = { 4, -1, 17, -1, -1, -1, -1, -1 };
    CHECK(eligibleFor(aiDraw(1, laterAi)) == std::vector<int32_t>{ 17, 18, 19 });
    UNSCOPED_INFO("the ID the human chose is excluded even when its slot does not hold it");
    auto chosen        = aiDraw(1, fresh);
    chosen.chosenHuman = 18;
    CHECK(eligibleFor(chosen) == std::vector<int32_t>{ 17, 19 });

    UNSCOPED_INFO("network games, scenarios, humans and the Barbarian player get none");
    auto network        = aiDraw(1, fresh);
    network.networkGame = true;
    CHECK(eligibleFor(network).empty());
    auto scenario     = aiDraw(1, fresh);
    scenario.scenario = true;
    CHECK(eligibleFor(scenario).empty());
    CHECK(eligibleFor(aiDraw(0, fresh)).empty());
    CHECK(eligibleFor(aiDraw(5, fresh)).empty());
    CHECK(eligibleFor(aiDraw(-1, fresh)).empty());
    CHECK(eligibleFor(aiDraw(8, fresh)).empty());
    CHECK(!eligibleFor(aiDraw(4, fresh)).empty());
}

TEST_CASE("custom_civilization_ai_choice", "[ctest][custom-civilization-probe]")
{
    const std::array<int32_t, 3> three = { 17, 18, 19 };
    const std::array<int32_t, 2> two   = { 17, 19 };
    const auto                   state = [](uint32_t value)
    {
        return value << 16;
    };

    UNSCOPED_INFO("never");
    for (uint32_t value = 0; value < 64; ++value)
    {
        CHECK(!probe::ChooseAiCivilization(probe::kAiNever, state(value), three));
    }
    UNSCOPED_INFO("equal share: only draws of 16 and above take a custom ID");
    for (uint32_t value = 0; value < 16; ++value)
    {
        CHECK(!probe::ChooseAiCivilization(probe::kAiDraw, state(value), three));
    }
    CHECK(probe::ChooseAiCivilization(probe::kAiDraw, state(16), three) == 17);
    CHECK(probe::ChooseAiCivilization(probe::kAiDraw, state(17), three) == 18);
    CHECK(probe::ChooseAiCivilization(probe::kAiDraw, state(18), three) == 19);
    CHECK(!probe::ChooseAiCivilization(probe::kAiDraw, state(19), three));
    CHECK(probe::ChooseAiCivilization(probe::kAiDraw, state(16 + 19), three) == 17);
    CHECK(probe::ChooseAiCivilization(probe::kAiDraw, state(17), two) == 19);
    CHECK(!probe::ChooseAiCivilization(probe::kAiDraw, state(18), two));
    CHECK(probe::ChooseAiCivilization(probe::kAiDraw, 0x0010FFFFu, three) == 17);
    CHECK(!probe::ChooseAiCivilization(probe::kAiDraw, 0xFFFF, three));
    CHECK(!probe::ChooseAiCivilization(probe::kAiDraw, state(16), {}));

    UNSCOPED_INFO("each of the 16 + 3 results is equally likely over whole periods of the value");
    std::array<uint32_t, 3> hits{};
    for (uint32_t value = 0; value < 19 * 40; ++value)
    {
        if (const auto id = probe::ChooseAiCivilization(probe::kAiDraw, state(value), three))
        {
            ++hits[static_cast<size_t>(*id - 17)];
        }
    }
    CHECK(hits[0] == hits[1]);
    CHECK(hits[1] == hits[2]);

    UNSCOPED_INFO("every: the lowest eligible ID, whatever the state");
    for (const uint32_t value : { 0u, 7u, 16u, 0xFFFFu })
    {
        CHECK(probe::ChooseAiCivilization(probe::kAiEvery, state(value), three) == 17);
        CHECK(probe::ChooseAiCivilization(probe::kAiEvery, state(value), two) == 17);
    }
    CHECK(!probe::ChooseAiCivilization(probe::kAiEvery, 0, {}));
    CHECK(!probe::ChooseAiCivilization(3, state(16), three));
    CHECK(!probe::ChooseAiCivilization(-1, state(16), three));

    UNSCOPED_INFO("every places each ID once across the AI slots in order");
    std::array<int32_t, 8> slots = { 4, -1, -1, -1, -1, -1, -1, -1 };
    for (int32_t player = 1; player < 5; ++player)
    {
        const auto id = probe::AiCivilizationFor(probe::kAiEvery, aiDraw(player, slots), 0);
        if (player <= 3)
        {
            REQUIRE(id);
            CHECK(*id == 16 + player);
            slots[static_cast<size_t>(player)] = *id;
        }
        else
        {
            CHECK(!id);
        }
    }
    UNSCOPED_INFO("a redraw of the same player sees its own slot and still gets an ID");
    CHECK(probe::AiCivilizationFor(probe::kAiEvery, aiDraw(2, slots), 0) == 18);
    UNSCOPED_INFO("the draw shares the eligibility rules, and mode 0 places nothing");
    CHECK(!probe::AiCivilizationFor(probe::kAiNever, aiDraw(1, slots), 0));
    CHECK(!probe::AiCivilizationFor(probe::kAiDraw, aiDraw(4, slots), state(16)));
    CHECK(probe::AiCivilizationFor(probe::kAiDraw, aiDraw(1, slots), state(16)) == 17);
}

TEST_CASE("custom_civilization_human_random", "[ctest][custom-civilization-probe]")
{
    std::array<int32_t, 17> retail{};
    for (size_t i = 0; i < retail.size(); ++i)
    {
        retail[i] = static_cast<int32_t>(i);
    }
    const auto drawOf = [&](size_t loaded, std::span<const int32_t> taken, bool network = false, bool scenario = false)
    {
        return probe::HumanRandomDraw{ network, scenario, loaded, retail, taken };
    };
    const std::vector<int32_t> none;
    const auto                 next = [](uint32_t state)
    {
        return state * 214013u + 2531011u;
    };
    const auto shares = [&](const probe::HumanRandomDraw& draw)
    {
        std::map<int32_t, double> share;
        uint32_t                  state = 1;
        constexpr int             kRuns = 200000;
        for (int run = 0; run < kRuns; ++run)
        {
            state = next(state);
            share[probe::HumanRandomCivilization(draw, state, static_cast<uint32_t>(run)).value_or(-1)] += 1.0 / kRuns;
        }
        return share;
    };

    UNSCOPED_INFO("a network game, a scenario, no loaded ID and an empty pool keep the retail draw");
    for (uint32_t state = 0; state < 2000; ++state)
    {
        CHECK(!probe::HumanRandomCivilization(drawOf(3, none, true), state * 0x01010101u, state));
        CHECK(!probe::HumanRandomCivilization(drawOf(3, none, false, true), state * 0x01010101u, state));
        CHECK(!probe::HumanRandomCivilization(drawOf(0, none), state * 0x01010101u, state));
        CHECK(!probe::HumanRandomCivilization({ false, false, 3, {}, none }, state * 0x01010101u, state));
    }

    UNSCOPED_INFO("each loaded ID is one more equal entry of the 17 the pool holds");
    {
        const auto share = shares(drawOf(3, none));
        for (const int32_t id : { 17, 18, 19 })
        {
            CHECK(share.at(id) == Catch::Approx(1.0 / 20).margin(0.004));
        }
        CHECK(share.at(-1) == Catch::Approx(17.0 / 20).margin(0.01));
        CHECK(share.size() == 4);
        CHECK(probe::HumanRandomCivilization(drawOf(3, none), 0x12345678u, 5) == probe::HumanRandomCivilization(drawOf(3, none), 0x12345678u, 5));
    }
    UNSCOPED_INFO("only the loaded IDs can be drawn");
    {
        const auto share = shares(drawOf(2, none));
        CHECK(share.at(17) > 0);
        CHECK(share.at(18) > 0);
        CHECK(!share.contains(19));
    }
    UNSCOPED_INFO("a taken ID leaves the pool, and a taken custom ID is not drawn");
    {
        const std::vector<int32_t> takenRetail = { 3, 4, 5 };
        const auto                 share       = shares(drawOf(3, takenRetail));
        CHECK(share.at(17) == Catch::Approx(1.0 / 17).margin(0.004));
        const std::vector<int32_t> takenCustom = { 17, 19 };
        const auto                 rest        = shares(drawOf(3, takenCustom));
        CHECK(!rest.contains(17));
        CHECK(!rest.contains(19));
        CHECK(rest.at(18) == Catch::Approx(1.0 / 18).margin(0.004));
        const std::vector<int32_t> takenAll = { 17, 18, 19 };
        for (uint32_t state = 0; state < 2000; ++state)
        {
            CHECK(!probe::HumanRandomCivilization(drawOf(3, takenAll), state * 0x01010101u, state));
        }
    }

    UNSCOPED_INFO("with the retail redraw of 16 and above, every allowed ID is equally likely");
    {
        // Retail redraws a candidate that is taken or 16 or more.
        const std::vector<int32_t> taken = { 2, 9 };
        std::vector<int32_t>       pool;
        for (const int32_t id : retail)
        {
            if (id != 2 && id != 9)
            {
                pool.push_back(id);
            }
        }
        std::mt19937                 candidates(7);
        std::mt19937                 states(11);
        std::map<int32_t, int>       count;
        constexpr int                kTrials = 300000;
        const probe::HumanRandomDraw draw    = drawOf(3, taken);
        for (int trial = 0; trial < kTrials; ++trial)
        {
            for (;;)
            {
                const int32_t candidate = pool[candidates() % pool.size()];
                if (const auto custom = probe::HumanRandomCivilization(draw, states(), static_cast<uint32_t>(trial)))
                {
                    ++count[*custom];
                    break;
                }
                if (candidate < 16)
                {
                    ++count[candidate];
                    break;
                }
            }
        }
        // 14 retail IDs of the 16 minus 2 taken, and 3 custom ones.
        CHECK(count.size() == 17);
        for (const auto& [id, hits] : count)
        {
            UNSCOPED_INFO("id " << id);
            CHECK(static_cast<double>(hits) / kTrials == Catch::Approx(1.0 / 17).margin(0.004));
        }
    }

    UNSCOPED_INFO("the candidate and the pick come from one state the game may reduce by a modulus");
    {
        for (const uint64_t modulus : { uint64_t{ 0 }, uint64_t{ 1 }, uint64_t{ 16 }, uint64_t{ 17 }, uint64_t{ 2147483629 } })
        {
            UNSCOPED_INFO("modulus " << modulus);
            const probe::HumanRandomDraw draw = drawOf(3, none);
            std::map<int32_t, int>       count;
            uint32_t                     state   = 12345;
            uint32_t                     counter = 0;
            constexpr int                kTrials = 200000;
            for (int trial = 0; trial < kTrials; ++trial)
            {
                for (;;)
                {
                    state                    = next(state);
                    const uint64_t reduced   = modulus == 0 ? state : state % modulus;
                    const uint64_t span      = modulus == 0 ? (uint64_t{ 1 } << 32) : modulus;
                    const int32_t  candidate = retail[static_cast<size_t>(reduced * retail.size() / span)];
                    if (const auto custom = probe::HumanRandomCivilization(draw, static_cast<uint32_t>(reduced), ++counter))
                    {
                        ++count[*custom];
                        break;
                    }
                    if (candidate < 16)
                    {
                        ++count[candidate];
                        break;
                    }
                }
            }
            for (const int32_t id : { 17, 18, 19 })
            {
                CHECK(static_cast<double>(count[id]) / kTrials == Catch::Approx(1.0 / 19).epsilon(0.3));
            }
        }
    }

    UNSCOPED_INFO("the hook needs no guest memory and leaves the registers alone with the probe off");
    {
        PPCRegister candidate = registerWith(16);
        PPCRegister screen    = registerWith(0x40000000);
        PPCRegister state     = registerWith(0x9E3779B1);
        PPCRegister count     = registerWith(7);
        definition::SetLoaded({});
        CHECK(!CivProbeSelectRandom(candidate, screen, state, count));
        CHECK(candidate.u64 == 16);
    }
}

namespace
{

// Pool indices: 1 "16", 2 "barbarian".
struct LookupLayout
{
    size_t chain     = 0; // Start of the first compare after the barbarian one.
    size_t barbarian = 0;
    size_t fallback  = 0;
    size_t end       = 0; // The push register 1 that returns.
};

constexpr size_t kCompareBytes = 13;
constexpr size_t kChainBytes   = 2 * kCompareBytes + 5;
constexpr size_t kHeaderBytes  = 13;
constexpr size_t kTagHead      = 6;

void appendBytes(std::vector<uint8_t>& out, std::initializer_list<uint8_t> bytes)
{
    out.insert(out.end(), bytes);
}

void appendCompare(std::vector<uint8_t>& out, uint8_t constant, size_t target)
{
    const auto offset = static_cast<int16_t>(static_cast<int64_t>(target) - static_cast<int64_t>(out.size() + kCompareBytes));
    appendBytes(out, { 0x96, 0x04, 0x00, 0x04, 0x00, 0x08, constant, 0x66, 0x9D, 0x02, 0x00, static_cast<uint8_t>(offset), static_cast<uint8_t>(offset >> 8) });
}

void appendJump(std::vector<uint8_t>& out, size_t target)
{
    const auto offset = static_cast<int16_t>(static_cast<int64_t>(target) - static_cast<int64_t>(out.size() + 5));
    appendBytes(out, { 0x99, 0x02, 0x00, static_cast<uint8_t>(offset), static_cast<uint8_t>(offset >> 8) });
}

// The copy with positions jumps 32 over the fallback store and the two position
// stores. Retail number compares, pool entries 6 on, come before the "16" one.
std::vector<uint8_t> lookupBody(std::span<const std::string_view> pool, LookupLayout& layout, bool positioned = false, size_t retailCompares = 0)
{
    std::vector<uint8_t> body;
    size_t               size = 2;
    for (const auto text : pool)
    {
        size += text.size() + 1;
    }
    appendBytes(body, { 0x88, static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8), static_cast<uint8_t>(pool.size()), static_cast<uint8_t>(pool.size() >> 8) });
    for (const auto text : pool)
    {
        body.insert(body.end(), text.begin(), text.end());
        body.push_back(0);
    }
    appendBytes(body, { 0x17, 0x17 });
    for (size_t i = 0; i < retailCompares; ++i)
    {
        appendCompare(body, static_cast<uint8_t>(6 + i), 0);
    }
    layout.chain      = body.size() + 2 * kCompareBytes;
    const size_t stub = layout.chain + kChainBytes;
    layout.barbarian  = stub + 10 + (positioned ? 22 : 0) + 5;
    layout.fallback   = layout.barbarian + 15;
    layout.end        = layout.fallback + 10;
    appendCompare(body, 1, layout.barbarian);
    appendCompare(body, 2, layout.barbarian);
    appendCompare(body, 3, layout.fallback);
    appendCompare(body, 4, layout.fallback);
    appendJump(body, layout.fallback);
    REQUIRE(body.size() == layout.chain + kChainBytes);
    appendBytes(body, { 0x96, 0x02, 0x00, 0x08, 0x00, 0x87, 0x01, 0x00, 0x01, 0x17 });
    if (positioned)
    {
        appendBytes(body, { 0x96, 0x07, 0x00, 0x08, 0x04, 0x07, 0x7C, 0x01, 0x00, 0x00, 0x1D });
        appendBytes(body, { 0x96, 0x07, 0x00, 0x08, 0x06, 0x07, 0x03, 0x00, 0x00, 0x00, 0x1D });
    }
    appendJump(body, layout.end + (positioned ? 22 : 0));
    REQUIRE(body.size() == layout.barbarian);
    appendBytes(body, { 0x96, 0x02, 0x00, 0x08, 0x02, 0x87, 0x01, 0x00, 0x01, 0x17 });
    appendBytes(body, { 0x99, 0x02, 0x00, positioned ? uint8_t{ 0x20 } : uint8_t{ 0x0A }, 0x00 });
    appendBytes(body, { 0x96, 0x02, 0x00, 0x08, 0x05, 0x87, 0x01, 0x00, 0x01, 0x17 });
    REQUIRE(body.size() == layout.end);
    if (positioned)
    {
        appendBytes(body, { 0x96, 0x07, 0x00, 0x08, 0x04, 0x07, 0xC1, 0x01, 0x00, 0x00, 0x1D });
        appendBytes(body, { 0x96, 0x07, 0x00, 0x08, 0x06, 0x07, 0x2F, 0x00, 0x00, 0x00, 0x1D });
    }
    appendBytes(body, { 0x96, 0x02, 0x00, 0x04, 0x01, 0x3E });
    return body;
}

std::vector<uint8_t> tagBytes(uint32_t code, const std::vector<uint8_t>& body)
{
    std::vector<uint8_t> tag;
    const uint32_t       head = (code << 6) | 0x3F;
    appendBytes(tag, { static_cast<uint8_t>(head), static_cast<uint8_t>(head >> 8) });
    for (uint32_t shift = 0; shift < 32; shift += 8)
    {
        tag.push_back(static_cast<uint8_t>(body.size() >> shift));
    }
    tag.insert(tag.end(), body.begin(), body.end());
    return tag;
}

constexpr std::array<std::string_view, 6>  kLookupPool     = { "rome", "16", "barbarian", "-1", "17", "unknown" };
constexpr std::array<std::string_view, 22> kPositionedPool = { "rome", "16", "barbarian", "-1", "17", "unknown", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15" };
constexpr size_t                           kRetailNumbers  = 16;

std::vector<uint8_t> movieOf(std::initializer_list<std::vector<uint8_t>> tags)
{
    std::vector<uint8_t> movie = { 'G', 'F', 'X', 8, 0, 0, 0, 0, 0, 0, 12, 1, 0 };
    REQUIRE(movie.size() == kHeaderBytes);
    for (const auto& tag : tags)
    {
        movie.insert(movie.end(), tag.begin(), tag.end());
    }
    appendBytes(movie, { 0, 0 });
    return movie;
}

} // namespace

TEST_CASE("custom_civilization_leader_thumbnail_movie", "[ctest][custom-civilization-probe]")
{
    LookupLayout layout;
    const auto   body    = lookupBody(kLookupPool, layout);
    const auto   tag     = tagBytes(12, body);
    const auto   movie   = movieOf({ tag });
    const size_t chain   = kHeaderBytes + kTagHead + layout.chain;
    const size_t fromTag = kHeaderBytes + kTagHead;
    REQUIRE(movie[fromTag] == 0x88);

    UNSCOPED_INFO("the two compares and the jump become: return register 0 above 16");
    {
        std::vector<uint8_t> patched = movie;
        REQUIRE(probe::PatchLeaderThumbnailMovie(patched) == 1);
        const int64_t              ifOffset = static_cast<int64_t>(layout.fallback) - static_cast<int64_t>(layout.chain + 16);
        const int64_t              toEnd    = static_cast<int64_t>(layout.end) - static_cast<int64_t>(layout.chain + 31);
        const std::vector<uint8_t> expected = {
            0x96, 0x04, 0x00, 0x04, 0x00, 0x08, 0x01, 0x68, 0x12, 0x12, 0x12, 0x9D, 0x02, 0x00, static_cast<uint8_t>(ifOffset), static_cast<uint8_t>(ifOffset >> 8), 0x96, 0x02, 0x00, 0x04, 0x00, 0x87, 0x01, 0x00, 0x01, 0x17, 0x99, 0x02, 0x00, static_cast<uint8_t>(toEnd), static_cast<uint8_t>(toEnd >> 8)
        };
        CHECK(std::vector<uint8_t>(patched.begin() + chain, patched.begin() + chain + 31) == expected);
        for (size_t at = 0; at < movie.size(); ++at)
        {
            if (at < chain || at >= chain + 31)
            {
                REQUIRE(patched[at] == movie[at]);
            }
        }
        UNSCOPED_INFO("a second pass finds no chain to replace");
        std::vector<uint8_t> again = patched;
        CHECK(probe::PatchLeaderThumbnailMovie(again) == 0);
        CHECK(again == patched);
    }

    UNSCOPED_INFO("inside a sprite the pool is still found");
    {
        std::vector<uint8_t> sprite = { 1, 0, 1, 0 };
        const auto           inner  = tagBytes(12, body);
        sprite.insert(sprite.end(), inner.begin(), inner.end());
        appendBytes(sprite, { 0, 0 });
        auto nested = movieOf({ tagBytes(39, sprite) });
        CHECK(probe::PatchLeaderThumbnailMovie(nested) == 1);
    }

    UNSCOPED_INFO("a movie that is not exactly as read is left alone");
    const auto untouched = [](std::vector<uint8_t> candidate)
    {
        const std::vector<uint8_t> before = candidate;
        CHECK(probe::PatchLeaderThumbnailMovie(candidate) == 0);
        CHECK(candidate == before);
    };
    {
        LookupLayout                    other;
        std::array<std::string_view, 6> pool = kLookupPool;
        pool[2]                              = "barbarial";
        untouched(movieOf({ tagBytes(12, lookupBody(pool, other)) }));
        pool    = kLookupPool;
        pool[1] = "15";
        untouched(movieOf({ tagBytes(12, lookupBody(pool, other)) }));
        pool    = kLookupPool;
        pool[1] = "barbarian";
        pool[2] = "16";
        untouched(movieOf({ tagBytes(12, lookupBody(pool, other)) }));
        untouched(movieOf({}));
        untouched({});
        untouched(std::vector<uint8_t>(movie.begin(), movie.begin() + 20));
    }
    {
        const auto changed = [&](int64_t offset, uint8_t value)
        {
            std::vector<uint8_t> candidate                                       = movie;
            candidate[static_cast<size_t>(static_cast<int64_t>(chain) + offset)] = value;
            return candidate;
        };
        const auto plusOne = [&](int64_t offset)
        {
            return changed(offset, static_cast<uint8_t>(movie[static_cast<size_t>(static_cast<int64_t>(chain) + offset)] + 1));
        };
        untouched(changed(7, 0x67));
        untouched(changed(13 + 7, 0x67));
        untouched(plusOne(11));
        untouched(plusOne(13 + 11));
        untouched(changed(26, 0x9D));
        untouched(changed(26 + 3, 0x00));
        untouched(plusOne(26 + 3));
        untouched(changed(26 + 1, 0x03));
        untouched(changed(-13 + 11, 0x00));
        untouched(changed(-26 + 4, 0x01));
        untouched(changed(-26 + 11, 0x00));
    }
    {
        LookupLayout other;
        untouched(movieOf({ tag, tagBytes(12, lookupBody(kLookupPool, other)) }));
        std::vector<uint8_t> later = body;
        later.insert(later.begin(), { 0x17, 0x17 });
        untouched(movieOf({ tagBytes(12, later) }));
        std::vector<uint8_t> bare(body.begin() + (layout.chain - 2 * kCompareBytes - 2), body.end());
        untouched(movieOf({ tagBytes(12, bare) }));
    }
}

TEST_CASE("custom_civilization_leader_portrait_movie", "[ctest][custom-civilization-probe]")
{
    LookupLayout layout;
    const auto   body    = lookupBody(kPositionedPool, layout, true, kRetailNumbers);
    const auto   tag     = tagBytes(12, body);
    const auto   movie   = movieOf({ tag });
    const size_t fromTag = kHeaderBytes + kTagHead;
    const size_t chain   = fromTag + layout.chain;
    REQUIRE(movie[fromTag] == 0x88);
    const auto untouched = [](std::vector<uint8_t> candidate)
    {
        const std::vector<uint8_t> before = candidate;
        CHECK(probe::PatchLeaderPortraitMovie(candidate) == 0);
        CHECK(candidate == before);
    };

    {
        namespace lobby = rerevved::custom_civilization_lobby;
        lobby::SetStagingMoviePatched(false);
        auto staging = movie;
        CHECK(lobby::PatchStagingMovie({}) == 0);
        CHECK_FALSE(lobby::StagingMoviePatched());
        auto         invalid   = movie;
        const size_t placement = fromTag + layout.barbarian - 27;
        invalid[placement + 6] ^= 1;
        const auto before = invalid;
        CHECK(lobby::PatchStagingMovie(invalid) == 0);
        CHECK(invalid == before);
        CHECK_FALSE(lobby::StagingMoviePatched());
        REQUIRE(lobby::PatchStagingMovie(staging) == 1);
        const auto target = [&](size_t end)
        {
            return end + static_cast<int16_t>(staging[end - 2] | (staging[end - 1] << 8));
        };
        CHECK(target(chain + 16) == fromTag + layout.fallback);
        CHECK(target(chain + kChainBytes) == placement);
        CHECK(target(fromTag + layout.barbarian) == fromTag + layout.end + 22);
        CHECK(std::equal(staging.begin() + placement, staging.end(), movie.begin() + placement));
        CHECK(lobby::PatchStagingMovie(staging) == 0);
        CHECK(lobby::StagingMoviePatched());
        lobby::SetStagingMoviePatched(false);
    }

    UNSCOPED_INFO("the chain end is replaced as in the thumbnail copy, landing on the positions");
    {
        std::vector<uint8_t> patched = movie;
        REQUIRE(probe::PatchLeaderPortraitMovie(patched) == 1);
        const int64_t              ifOffset = static_cast<int64_t>(layout.fallback) - static_cast<int64_t>(layout.chain + 16);
        const int64_t              toEnd    = static_cast<int64_t>(layout.end) - static_cast<int64_t>(layout.chain + 31);
        const std::vector<uint8_t> expected = {
            0x96, 0x04, 0x00, 0x04, 0x00, 0x08, 0x01, 0x68, 0x12, 0x12, 0x12, 0x9D, 0x02, 0x00, static_cast<uint8_t>(ifOffset), static_cast<uint8_t>(ifOffset >> 8), 0x96, 0x02, 0x00, 0x04, 0x00, 0x87, 0x01, 0x00, 0x01, 0x17, 0x99, 0x02, 0x00, static_cast<uint8_t>(toEnd), static_cast<uint8_t>(toEnd >> 8)
        };
        CHECK(std::vector<uint8_t>(patched.begin() + chain, patched.begin() + chain + 31) == expected);
        for (size_t at = 0; at < movie.size(); ++at)
        {
            if (at < chain || at >= chain + 31)
            {
                REQUIRE(patched[at] == movie[at]);
            }
        }
        UNSCOPED_INFO("the jump lands on the first position store, past the fallback name store");
        CHECK(patched[fromTag + layout.end] == 0x96);
        CHECK(patched[fromTag + layout.end + 1] == 0x07);
        CHECK(patched[fromTag + layout.fallback] == 0x96);
        CHECK(layout.end == layout.fallback + 10);
        UNSCOPED_INFO("a second pass finds no chain to replace");
        std::vector<uint8_t> again = patched;
        CHECK(probe::PatchLeaderPortraitMovie(again) == 0);
        CHECK(again == patched);
    }

    UNSCOPED_INFO("each patch matches only its own copy, and a movie with both takes both");
    {
        LookupLayout thumbnailLayout;
        const auto   thumbnailTag = tagBytes(12, lookupBody(kLookupPool, thumbnailLayout));
        untouched(movieOf({ thumbnailTag }));
        std::vector<uint8_t> thumbnailOnly = movieOf({ tag });
        CHECK(probe::PatchLeaderThumbnailMovie(thumbnailOnly) == 0);
        CHECK(thumbnailOnly == movie);

        std::vector<uint8_t> both = movieOf({ thumbnailTag, tag });
        REQUIRE(probe::PatchLeaderThumbnailMovie(both) == 1);
        REQUIRE(probe::PatchLeaderPortraitMovie(both) == 1);
        const std::vector<uint8_t> patchedBoth = both;
        CHECK(probe::PatchLeaderThumbnailMovie(both) == 0);
        CHECK(probe::PatchLeaderPortraitMovie(both) == 0);
        CHECK(both == patchedBoth);
    }

    UNSCOPED_INFO("a movie that is not exactly as read is left alone");
    {
        LookupLayout                     other;
        std::array<std::string_view, 22> pool = kPositionedPool;
        pool[2]                               = "barbarial";
        untouched(movieOf({ tagBytes(12, lookupBody(pool, other, true, kRetailNumbers)) }));
        pool    = kPositionedPool;
        pool[1] = "15";
        untouched(movieOf({ tagBytes(12, lookupBody(pool, other, true, kRetailNumbers)) }));
        UNSCOPED_INFO("a chain without the earlier retail compares, or short of one, is not the lookup");
        untouched(movieOf({ tagBytes(12, lookupBody(kPositionedPool, other, true)) }));
        untouched(movieOf({ tagBytes(12, lookupBody(kPositionedPool, other, true, kRetailNumbers - 1)) }));
        pool     = kPositionedPool;
        pool[21] = "99";
        untouched(movieOf({ tagBytes(12, lookupBody(pool, other, true, kRetailNumbers)) }));
        pool    = kPositionedPool;
        pool[7] = "00";
        untouched(movieOf({ tagBytes(12, lookupBody(pool, other, true, kRetailNumbers)) }));
        untouched(movieOf({}));
        untouched({});
        untouched(movieOf({ tag, tagBytes(12, lookupBody(kPositionedPool, other, true, kRetailNumbers)) }));
        const auto changed = [&](size_t at, uint8_t value)
        {
            std::vector<uint8_t> candidate = movie;
            candidate[at]                  = value;
            return candidate;
        };
        untouched(changed(fromTag + layout.barbarian + 10 + 3, 0x1F));
        untouched(changed(fromTag + layout.end, 0x97));
        untouched(changed(fromTag + layout.end + 1, 0x02));
        untouched(changed(chain + 7, 0x67));
        untouched(changed(chain + 13 + 7, 0x67));
        untouched(changed(chain + 26, 0x9D));
        untouched(changed(chain + 11, static_cast<uint8_t>(movie[chain + 11] + 1)));
    }
}

namespace
{

// MPEG-2 Layer 3 frames of 64 kbit/s at 22050 Hz, 208 bytes each.
constexpr size_t kMp3FrameSize = 208;

std::vector<uint8_t> mp3Bytes(size_t frames, uint8_t filler = 0x5A)
{
    std::vector<uint8_t> file(frames * kMp3FrameSize, filler);
    for (size_t at = 0; at < file.size(); at += kMp3FrameSize)
    {
        std::copy_n(std::array<uint8_t, 4>{ 0xFF, 0xF3, 0x80, 0x54 }.begin(), 4, file.begin() + static_cast<std::ptrdiff_t>(at));
    }
    return file;
}

void writeBytes(const std::filesystem::path& path, std::span<const uint8_t> bytes)
{
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

constexpr std::string_view kScriptsXml =
    "<Script2DFile>\r\n"
    "\t<Script2DSounds>\r\n"
    "\t\t<Script2DSound>\r\n"
    "\t\t\t<ScriptID>AS2D_MUSIC_LEADER_GREET_AME</ScriptID>\r\n"
    "\t\t\t<SoundID>SND_AME_LINCOLN_MUSIC</SoundID>\r\n"
    "\t\t\t<iMinVolume>60</iMinVolume>\r\n"
    "\t\t</Script2DSound>\r\n"
    "\t\t<Script2DSound>\r\n"
    "\t\t\t<ScriptID>AS2D_MUSIC_LEADER_GREET_AME_SHORT</ScriptID>\r\n"
    "\t\t\t<SoundID>SND_AME_LINCOLN_MUSIC_SHORT</SoundID>\r\n"
    "\t\t\t<iMinVolume>50</iMinVolume>\r\n"
    "\t\t</Script2DSound>\r\n"
    "\t</Script2DSounds>\r\n"
    "</Script2DFile>\r\n";

constexpr std::string_view kDefinesXml =
    "<AudioDefinesFile>\r\n"
    "\t<SoundDatas>\r\n"
    "\t\t<SoundData>\r\n"
    "\t\t\t<SoundID>SND_AME_LINCOLN_MUSIC</SoundID>\r\n"
    "\t\t\t<Filename>AmericaMusic</Filename>\r\n"
    "\t\t\t<LoadType>DYNAMIC_RES</LoadType>\r\n"
    "\t\t\t<bDontCache>1</bDontCache>\r\n"
    "\t\t</SoundData>\r\n"
    "\t\t<SoundData>\r\n"
    "\t\t\t<SoundID>SND_AME_LINCOLN_MUSIC_SHORT</SoundID>\r\n"
    "\t\t\t<Filename>AmericaMusicShort</Filename>\r\n"
    "\t\t\t<LoadType>DYNAMIC_RES</LoadType>\r\n"
    "\t\t</SoundData>\r\n"
    "\t</SoundDatas>\r\n"
    "</AudioDefinesFile>\r\n";

std::string withText(std::string_view text, std::string_view from, std::string_view to)
{
    std::string  result(text);
    const size_t at = result.find(from);
    REQUIRE(at != std::string::npos);
    result.replace(at, from.size(), to);
    return result;
}

} // namespace

TEST_CASE("custom_civilization_music_package", "[ctest][custom-civilization-probe]")
{
    const auto folder = std::filesystem::temp_directory_path() / ("rerevved-custom-civilization-music-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(folder);
    std::ofstream(folder / "people.toml") << kValidDefinition;
    writeBytes(folder / definition::kIconFile, ddsImage(128, 128));
    writeBytes(folder / definition::kLeaderFile, ddsImage(128, 128));
    writeBytes(folder / definition::kLeaderLargeFile, ddsImage(360, 348));
    std::string error;
    const auto  load = [&]
    {
        error.clear();
        return definition::LoadDefinition(folder, "people.toml", error);
    };

    UNSCOPED_INFO("a package without music behaves as before");
    auto plain = load();
    REQUIRE(plain);
    CHECK(plain->music.empty());
    CHECK(definition::GreetingMusic(*plain, false).empty());
    CHECK(definition::GreetingMusic(*plain, true).empty());
    writeBytes(folder / definition::kMusicShortFile, mp3Bytes(1));
    plain = load();
    REQUIRE(plain);
    CHECK(plain->music.empty());
    CHECK(plain->musicShort.empty());
    std::filesystem::remove(folder / definition::kMusicShortFile);

    UNSCOPED_INFO("the first music serves both contacts without a short one");
    writeBytes(folder / definition::kMusicFile, mp3Bytes(2, 1));
    const auto first = load();
    REQUIRE(first);
    CHECK(first->music.size() == 2 * kMp3FrameSize);
    CHECK(definition::GreetingMusic(*first, false).size() == 2 * kMp3FrameSize);
    CHECK(definition::GreetingMusic(*first, true).data() == definition::GreetingMusic(*first, false).data());

    UNSCOPED_INFO("a short music serves the later contacts");
    writeBytes(folder / definition::kMusicShortFile, mp3Bytes(1, 2));
    const auto both = load();
    REQUIRE(both);
    CHECK(definition::GreetingMusic(*both, false).size() == 2 * kMp3FrameSize);
    CHECK(definition::GreetingMusic(*both, true).size() == kMp3FrameSize);
    CHECK(definition::GreetingMusic(*both, true).back() == 2);

    UNSCOPED_INFO("the largest accepted file is the size of the retail stand-in");
    CHECK(definition::kMusicSizeLimit == 71136);
    REQUIRE(definition::kMusicSizeLimit % kMp3FrameSize == 0);
    writeBytes(folder / definition::kMusicFile, mp3Bytes(definition::kMusicSizeLimit / kMp3FrameSize));
    CHECK(load());
    writeBytes(folder / definition::kMusicFile, mp3Bytes(definition::kMusicSizeLimit / kMp3FrameSize + 1));
    CHECK(!load());
    CHECK(error.starts_with("music.mp3:"));
    writeBytes(folder / definition::kMusicFile, {});
    CHECK(!load());
    CHECK(error.starts_with("music.mp3:"));
    writeBytes(folder / definition::kMusicFile, std::vector<uint8_t>{ 'R', 'I', 'F', 'F', 0, 0, 0, 0 });
    CHECK(!load());
    CHECK(error == "music.mp3: is not whole MPEG audio Layer 3 frames with no ID3 tag or other data");
    writeBytes(folder / definition::kMusicFile, mp3Bytes(1));
    writeBytes(folder / definition::kMusicShortFile, mp3Bytes(definition::kMusicSizeLimit / kMp3FrameSize + 1));
    CHECK(!load());
    CHECK(error.starts_with("music_short.mp3:"));
    writeBytes(folder / definition::kMusicShortFile, std::vector<uint8_t>{ 0xFF, 0xFD, 0x80, 0x54 });
    CHECK(!load());
    CHECK(error.starts_with("music_short.mp3:"));
    std::filesystem::remove_all(folder);

    UNSCOPED_INFO("a file is whole frames and nothing else");
    const auto framesOf = [](std::vector<uint8_t> bytes)
    {
        return definition::IsMpegLayer3(bytes);
    };
    CHECK(framesOf(mp3Bytes(1)));
    CHECK(framesOf(mp3Bytes(5)));
    CHECK(!framesOf({}));
    CHECK(!framesOf({ 0xFF, 0xF3, 0x80, 0x54 }));
    auto cutOff = mp3Bytes(2);
    cutOff.pop_back();
    CHECK(!framesOf(cutOff));
    auto trailing = mp3Bytes(2);
    trailing.push_back(0);
    CHECK(!framesOf(trailing));
    auto broken               = mp3Bytes(3);
    broken[kMp3FrameSize + 1] = 0xFD;
    CHECK(!framesOf(broken));
    std::vector<uint8_t> tagged = { 'I', 'D', '3', 3, 0, 0, 0, 0, 0, 3, 9, 9, 9 };
    const auto           frame  = mp3Bytes(1);
    tagged.insert(tagged.end(), frame.begin(), frame.end());
    CHECK(!framesOf(tagged));
    auto v1 = mp3Bytes(1);
    v1.insert(v1.end(), { 'T', 'A', 'G' });
    v1.resize(v1.size() + 125, 0);
    CHECK(!framesOf(v1));

    UNSCOPED_INFO("frame lengths of each version, with padding");
    const auto frameOf = [](uint8_t versionLayer, uint8_t rateBits, size_t length)
    {
        std::vector<uint8_t> bytes(length, 0);
        bytes[0] = 0xFF;
        bytes[1] = versionLayer;
        bytes[2] = rateBits;
        return bytes;
    };
    // MPEG-1 128 kbit/s at 44100 Hz: 417 bytes, 418 with padding.
    CHECK(framesOf(frameOf(0xFB, 0x90, 417)));
    CHECK(!framesOf(frameOf(0xFB, 0x90, 416)));
    CHECK(framesOf(frameOf(0xFB, 0x92, 418)));
    // MPEG-2.5 32 kbit/s at 11025 Hz: 72 * 32000 / 11025 = 208 bytes.
    CHECK(framesOf(frameOf(0xE3, 0x40, 208)));
    CHECK(!framesOf(frameOf(0xFD, 0x90, 417)));
    CHECK(!framesOf(frameOf(0xEB, 0x90, 417)));
    CHECK(!framesOf(frameOf(0xC3, 0x90, 417)));
    CHECK(!framesOf(frameOf(0xFB, 0x00, 417)));
    CHECK(!framesOf(frameOf(0xFB, 0xF0, 417)));
    CHECK(!framesOf(frameOf(0xFB, 0x9C, 417)));
}

TEST_CASE("custom_civilization_greeting_names", "[ctest][custom-civilization-probe]")
{
    CHECK(probe::GreetingEventName(17, false) == "AS2D_MUSIC_LEADER_GREET_C17");
    CHECK(probe::GreetingEventName(19, true) == "AS2D_MUSIC_LEADER_GREET_C19_SHORT");
    CHECK(probe::GreetingSoundId(18, false) == "SND_C18_MUSIC");
    CHECK(probe::GreetingSoundId(18, true) == "SND_C18_MUSIC_SHORT");
    CHECK(probe::GreetingFileStem(17, false) == "Civ17Music");
    CHECK(probe::GreetingFileStem(17, true) == "Civ17MusicShort");
    CHECK(probe::GreetingFileName(19, true) == "Civ19MusicShort.mp3");
    // Same length as a retail name, so it is rewritten in place.
    CHECK(probe::GreetingEventName(17, false).size() == probe::kStandInGreetingEvent.size());

    UNSCOPED_INFO("only the stand-in event of a custom ID is rewritten");
    CHECK(probe::RewriteGreetingEvent("AS2D_MUSIC_LEADER_GREET_AME", 17) == "AS2D_MUSIC_LEADER_GREET_C17");
    CHECK(probe::RewriteGreetingEvent("AS2D_MUSIC_LEADER_GREET_AME_SHORT", 19) == "AS2D_MUSIC_LEADER_GREET_C19_SHORT");
    for (const int32_t civilization : { 0, 7, 16, 20 })
    {
        CHECK(!probe::RewriteGreetingEvent("AS2D_MUSIC_LEADER_GREET_AME", civilization));
    }
    for (const std::string_view other : { "", "AS2D_MUSIC_LEADER_GREET_ENG", "AS2D_MUSIC_LEADER_GREET_ENG_SHORT", "as2d_music_leader_greet_ame", "AS2D_MUSIC_LEADER_GREET_AME ", "AS2D_MUSIC_LEADER_GREET_AME_SHORT_", "XAS2D_MUSIC_LEADER_GREET_AME", "AS2D_MUSIC_LEADER_GREET_C17" })
    {
        CHECK(!probe::RewriteGreetingEvent(other, 17));
    }

    UNSCOPED_INFO("only the exact unnumbered mp3 of a custom ID is a greeting file");
    const auto request = probe::GreetingFileRequest("Civ17Music.mp3");
    REQUIRE(request);
    CHECK(request->civilization == 17);
    CHECK(!request->shortForm);
    const auto later = probe::GreetingFileRequest("civ19musicshort.MP3");
    REQUIRE(later);
    CHECK(later->civilization == 19);
    CHECK(later->shortForm);
    CHECK(probe::GreetingFileRequest("Resource\\Common\\Civ18Music.mp3"));
    CHECK(probe::GreetingFileRequest("Resource/Common/Civ18Music.mp3"));
    for (const std::string_view other : { "", "Civ17Music-000.mp3", "Civ17Music-001.mp3", "Civ17Music.wav", "Civ17Music.xma", "Civ17Music", "Civ16Music.mp3", "Civ20Music.mp3", "Civ170Music.mp3", "XCiv17Music.mp3", "Civ17Music.mp3x", "Civ17MusicLong.mp3", "FranceMusic.mp3" })
    {
        UNSCOPED_INFO(other);
        CHECK(!probe::GreetingFileRequest(other));
        CHECK(!probe::RedirectGreetingFile(other));
    }

    UNSCOPED_INFO("a greeting file is redirected to the retail stand-in in the same directory");
    CHECK(probe::RedirectGreetingFile("Civ17Music.mp3") == "FranceMusic.mp3");
    CHECK(probe::RedirectGreetingFile("CIV19MUSICSHORT.MP3") == "FranceMusic.mp3");
    CHECK(probe::RedirectGreetingFile("Resource\\Common\\Civ18Music.mp3") == "Resource\\Common\\FranceMusic.mp3");

    UNSCOPED_INFO("the audio XML files are told by name");
    CHECK(probe::AudioXmlFromName("Audio2DScripts.xml") == probe::AudioXml::Scripts);
    CHECK(probe::AudioXmlFromName("audio2dscripts.XML") == probe::AudioXml::Scripts);
    CHECK(probe::AudioXmlFromName("AudioDefines.xml") == probe::AudioXml::Defines);
    CHECK(probe::AudioXmlFromName("Common\\AudioDefines.xml") == probe::AudioXml::Defines);
    CHECK(probe::AudioXmlFromName("Audio3DScripts.xml") == probe::AudioXml::VoiceScripts);
    for (const std::string_view other : { "", "ExpansionDefines.xml", "VoiceD-3D.xml", "VoiceD-sounds.xml", "AudioContexts.xml", "AudioDefines.xml.bak", "MyAudioDefines.xml" })
    {
        CHECK(probe::AudioXmlFromName(other) == probe::AudioXml::None);
    }
}

TEST_CASE("custom_civilization_voice_names", "[ctest][custom-civilization-probe]")
{
    std::string error;
    const auto  parsed = definition::ParseDefinition(edited("starting_bonus = \"A Market.\"", "starting_bonus = \"A Market.\"\n[voice]\nstem = \"can92vox\"\ncode = \"CAN92\"\nentries = [1, 600, 1220]"), error);
    REQUIRE(parsed);
    CHECK(parsed->voice.stem == "can92vox");
    CHECK(parsed->voice.code == "CAN92");
    CHECK(parsed->voice.directory == "voice");
    REQUIRE(parsed->voice.clips.size() == 3);
    CHECK(parsed->voice.clips[0].code == 1);
    CHECK(parsed->voice.clips[1].code == 600);
    CHECK(parsed->voice.clips[2].code == 1220);

    CHECK(!definition::ParseDefinition(edited("starting_bonus = \"A Market.\"", "starting_bonus = \"A Market.\"\n[voice]\nstem = \"Can92vox\"\ncode = \"CAN92\"\nentries = [1]"), error));
    CHECK(error.starts_with("voice.stem:"));
    CHECK(!definition::ParseDefinition(edited("starting_bonus = \"A Market.\"", "starting_bonus = \"A Market.\"\n[voice]\nstem = \"can92vox\"\ncode = \"can92\"\nentries = [1]"), error));
    CHECK(error.starts_with("voice.code:"));
    CHECK(!definition::ParseDefinition(edited("starting_bonus = \"A Market.\"", "starting_bonus = \"A Market.\"\n[voice]\nstem = \"can92vox\"\ncode = \"CAN92\"\nentries = [1, 1]"), error));
    CHECK(error.starts_with("voice.entries:"));

    auto loaded                               = loadedDefinitions(1);
    loaded[0].definition.voice                = parsed->voice;
    loaded[0].definition.voice.clips[0].bytes = { 1, 2 };
    loaded[0].definition.voice.clips[1].bytes = { 3, 4 };
    loaded[0].definition.voice.clips[2].bytes = { 5, 6 };
    definition::SetLoaded(std::move(loaded));
    const std::array<int32_t, 1> oneCivilization = { 17 };
    CHECK(definition::HasVoice(17));
    CHECK(definition::AnyVoice());
    CHECK(definition::VoiceMusic(*definition::Find(17), 600).size() == 2);
    CHECK(definition::VoiceMusic(*definition::Find(17), 2).empty());
    REQUIRE(probe::VoiceFileRequest("voice\\can92vox600.mp3"));
    CHECK(probe::VoiceFileRequest("voice\\can92vox600.mp3")->code == 600);
    CHECK(probe::VoiceFileRequest("VOICE/CAN92VOX1220.MP3")->code == 1220);
    CHECK(probe::RedirectVoiceFile("voice/can92vox1.mp3") == "voice/FranceMusic.mp3");
    for (const std::string_view other : { "can92vox600", "can92vox600.wav", "can92vox600.mp3x", "can92vox6000.mp3", "voice/can92vox2.mp3" })
    {
        CHECK(!probe::VoiceFileRequest(other));
        CHECK(!probe::RedirectVoiceFile(other));
    }
    definition::SetLoaded({});
}

TEST_CASE("custom_civilization_voice_conflicts", "[ctest][custom-civilization-probe]")
{
    auto first                            = loadedDefinitions(1)[0].definition;
    first.voice.stem                      = "can92vox";
    first.voice.code                      = "CAN92";
    first.voice.clips                     = { { 1, {} } };
    auto duplicateId                      = first;
    duplicateId.voice.stem                = "othervox";
    auto duplicateBasename                = first;
    duplicateBasename.voice.code          = "OTHER";
    auto distinct                         = duplicateBasename;
    distinct.voice.stem                   = "othervox";
    distinct.voice.clips[0].code          = 2;
    auto ambiguousBasename                = first;
    ambiguousBasename.voice.stem          = "vox1";
    ambiguousBasename.voice.clips[0].code = 20;
    auto basenamePrefix                   = first;
    basenamePrefix.voice.stem             = "vox";
    basenamePrefix.voice.clips[0].code    = 120;
    auto ambiguousCode                    = first;
    ambiguousCode.voice.code              = "CAN9";
    ambiguousCode.voice.clips[0].code     = 2;
    auto codePrefix                       = first;
    codePrefix.voice.code                 = "CAN";
    codePrefix.voice.clips[0].code        = 92;
    CHECK(definition::VoiceConflicts(first, duplicateId));
    CHECK(definition::VoiceConflicts(first, duplicateBasename));
    CHECK_FALSE(definition::VoiceConflicts(first, distinct));
    CHECK(definition::VoiceConflicts(ambiguousBasename, basenamePrefix));
    CHECK(definition::VoiceConflicts(ambiguousCode, codePrefix));
}

TEST_CASE("custom_civilization_voice_paths", "[ctest][custom-civilization-probe]")
{
    const auto folder  = std::filesystem::temp_directory_path() / ("rerevved-custom-civilization-voice-paths-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto outside = folder.parent_path() / (folder.filename().string() + "-outside");
    REQUIRE(std::filesystem::create_directory(folder));
    REQUIRE(std::filesystem::create_directory(outside));
    std::ofstream(folder / "people.toml") << edited("starting_bonus = \"A Market.\"", "starting_bonus = \"A Market.\"\n[voice]\nstem = \"can92vox\"\ncode = \"CAN92\"\nentries = [1]");
    writeBytes(folder / definition::kIconFile, ddsImage(128, 128));
    writeBytes(folder / definition::kLeaderFile, ddsImage(128, 128));
    writeBytes(folder / definition::kLeaderLargeFile, ddsImage(360, 348));
    std::filesystem::create_directory(folder / "voice");
    writeBytes(outside / "can92vox1.mp3", mp3Bytes(1));
    writeBytes(folder / "voice" / "can92vox1.mp3", mp3Bytes(1));
    std::string error;
    const auto  load = [&]
    {
        error.clear();
        return definition::LoadDefinition(folder, "people.toml", error);
    };
    REQUIRE(load());

    std::error_code failure;
    std::filesystem::remove(folder / "voice", failure);
    std::filesystem::create_directory_symlink(outside, folder / "voice", failure);
    if (!failure)
    {
        CHECK(!load());
        CHECK(error.starts_with("voice: expected a plain directory"));
        std::filesystem::remove(folder / "voice", failure);
    }

    std::filesystem::create_directory(folder / "voice");
    std::filesystem::create_symlink(outside / "can92vox1.mp3", folder / "voice" / "can92vox1.mp3", failure);
    if (!failure)
    {
        CHECK(!load());
        CHECK(error.starts_with("voice/can92vox1.mp3: expected a plain file"));
    }
    std::filesystem::remove_all(folder);
    std::filesystem::remove_all(outside);
}

TEST_CASE("custom_civilization_voice_package_conflicts", "[ctest][custom-civilization-probe]")
{
    const auto mods = std::filesystem::temp_directory_path() / ("rerevved-custom-civilization-voice-conflicts-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directory(mods));
    const auto writePackage = [&mods](std::string_view id, std::string_view code, std::string_view stem, uint32_t entry)
    {
        const auto folder = mods / id;
        std::filesystem::create_directories(folder / "voice");
        std::ofstream(folder / "mod.toml") << "manifest_version = 2\n[mod]\nid = \"" << id << "\"\nname = \"Test\"\nversion = \"1.0\"\n"
                                           << "[content]\nkind = \"civilization\"\ndefinition = \"people.toml\"\n";
        std::ofstream(folder / "people.toml") << kValidDefinition << "[voice]\nstem = \"" << stem << "\"\ncode = \"" << code << "\"\nentries = [" << entry << "]\n";
        writeBytes(folder / definition::kIconFile, ddsImage(128, 128));
        writeBytes(folder / definition::kLeaderFile, ddsImage(128, 128));
        writeBytes(folder / definition::kLeaderLargeFile, ddsImage(360, 348));
        writeBytes(folder / "voice" / (std::string(stem) + std::to_string(entry) + ".mp3"), mp3Bytes(1));
    };
    writePackage("first", "CAN92", "can92vox", 1);
    writePackage("duplicate-id", "CAN92", "othervox", 1);
    writePackage("duplicate-name", "OTHER", "can92vox", 1);
    writePackage("distinct", "OTHER", "othervox", 2);

    auto catalog = rex::system::DiscoverModCatalog(mods, "1.0.0");
    REQUIRE(catalog.packages.size() == 4);
    catalog.SetActive("first", true, 0);
    catalog.SetActive("duplicate-id", true, 1);
    catalog.SetActive("duplicate-name", true, 2);
    catalog.SetActive("distinct", true, 3);
    definition::SetLoaded({});
    probe::LoadFromPackages(catalog);
    CHECK(probe::LoadedPackageIds() == std::vector<std::string>{ "first", "distinct" });
    std::filesystem::remove_all(mods);
    definition::SetLoaded({});
}

TEST_CASE("custom_civilization_greeting_gate", "[ctest][custom-civilization-probe]")
{
    const std::vector<int32_t> both  = { 17, 19 };
    const std::vector<int32_t> first = { 17 };
    const std::vector<int32_t> none;
    CHECK(probe::GreetingMusicInstalled(both, both, 17));
    CHECK(probe::GreetingMusicInstalled(both, both, 19));
    CHECK(!probe::GreetingMusicInstalled(both, both, 18));
    CHECK(!probe::GreetingMusicInstalled(first, both, 19));
    CHECK(!probe::GreetingMusicInstalled(both, first, 19));
    CHECK(probe::GreetingMusicInstalled(first, both, 17));
    CHECK(!probe::GreetingMusicInstalled(none, both, 17));
    CHECK(!probe::GreetingMusicInstalled(both, none, 17));
    CHECK(!probe::GreetingMusicInstalled(none, none, 17));
    const std::vector<int32_t> retail = { 7 };
    CHECK(!probe::GreetingMusicInstalled(retail, retail, 7));
}

TEST_CASE("custom_civilization_audio_xml_extension", "[ctest][custom-civilization-probe]")
{
    std::string reason;
    const auto  extend = [&reason](probe::AudioXml kind, std::string_view text, std::vector<int32_t> civilizations)
    {
        reason.clear();
        return probe::ExtendAudioXml(kind, text, civilizations, reason);
    };

    UNSCOPED_INFO("the script records are copies of the retail ones, with the IDs substituted");
    const std::string scriptsOne =
        "<Script2DFile>\r\n"
        "\t<Script2DSounds>\r\n"
        "\t\t<Script2DSound>\r\n"
        "\t\t\t<ScriptID>AS2D_MUSIC_LEADER_GREET_AME</ScriptID>\r\n"
        "\t\t\t<SoundID>SND_AME_LINCOLN_MUSIC</SoundID>\r\n"
        "\t\t\t<iMinVolume>60</iMinVolume>\r\n"
        "\t\t</Script2DSound>\r\n"
        "\t\t<Script2DSound>\r\n"
        "\t\t\t<ScriptID>AS2D_MUSIC_LEADER_GREET_AME_SHORT</ScriptID>\r\n"
        "\t\t\t<SoundID>SND_AME_LINCOLN_MUSIC_SHORT</SoundID>\r\n"
        "\t\t\t<iMinVolume>50</iMinVolume>\r\n"
        "\t\t</Script2DSound>\r\n"
        "\t\t<Script2DSound>\r\n"
        "\t\t\t<ScriptID>AS2D_MUSIC_LEADER_GREET_C17</ScriptID>\r\n"
        "\t\t\t<SoundID>SND_C17_MUSIC</SoundID>\r\n"
        "\t\t\t<iMinVolume>60</iMinVolume>\r\n"
        "\t\t</Script2DSound>\r\n"
        "\t\t<Script2DSound>\r\n"
        "\t\t\t<ScriptID>AS2D_MUSIC_LEADER_GREET_C17_SHORT</ScriptID>\r\n"
        "\t\t\t<SoundID>SND_C17_MUSIC_SHORT</SoundID>\r\n"
        "\t\t\t<iMinVolume>50</iMinVolume>\r\n"
        "\t\t</Script2DSound>\r\n"
        "\t</Script2DSounds>\r\n"
        "</Script2DFile>\r\n";
    const auto scripts = extend(probe::AudioXml::Scripts, kScriptsXml, { 17 });
    REQUIRE(scripts);
    CHECK(scripts->text == scriptsOne);
    CHECK(scripts->records == 2);

    UNSCOPED_INFO("the sound records carry the file stem");
    const std::string definesOne =
        "<AudioDefinesFile>\r\n"
        "\t<SoundDatas>\r\n"
        "\t\t<SoundData>\r\n"
        "\t\t\t<SoundID>SND_AME_LINCOLN_MUSIC</SoundID>\r\n"
        "\t\t\t<Filename>AmericaMusic</Filename>\r\n"
        "\t\t\t<LoadType>DYNAMIC_RES</LoadType>\r\n"
        "\t\t\t<bDontCache>1</bDontCache>\r\n"
        "\t\t</SoundData>\r\n"
        "\t\t<SoundData>\r\n"
        "\t\t\t<SoundID>SND_AME_LINCOLN_MUSIC_SHORT</SoundID>\r\n"
        "\t\t\t<Filename>AmericaMusicShort</Filename>\r\n"
        "\t\t\t<LoadType>DYNAMIC_RES</LoadType>\r\n"
        "\t\t</SoundData>\r\n"
        "\t\t<SoundData>\r\n"
        "\t\t\t<SoundID>SND_C19_MUSIC</SoundID>\r\n"
        "\t\t\t<Filename>Civ19Music</Filename>\r\n"
        "\t\t\t<LoadType>DYNAMIC_RES</LoadType>\r\n"
        "\t\t\t<bDontCache>1</bDontCache>\r\n"
        "\t\t</SoundData>\r\n"
        "\t\t<SoundData>\r\n"
        "\t\t\t<SoundID>SND_C19_MUSIC_SHORT</SoundID>\r\n"
        "\t\t\t<Filename>Civ19MusicShort</Filename>\r\n"
        "\t\t\t<LoadType>DYNAMIC_RES</LoadType>\r\n"
        "\t\t</SoundData>\r\n"
        "\t</SoundDatas>\r\n"
        "</AudioDefinesFile>\r\n";
    const auto defines = extend(probe::AudioXml::Defines, kDefinesXml, { 19 });
    REQUIRE(defines);
    CHECK(defines->text == definesOne);
    CHECK(defines->records == 2);

    UNSCOPED_INFO("several civilizations add their records in order, and line breaks are kept");
    std::string lfOnly(kScriptsXml);
    for (size_t at = lfOnly.find("\r\n"); at != std::string::npos; at = lfOnly.find("\r\n", at))
    {
        lfOnly.erase(at, 1);
    }
    const auto many = extend(probe::AudioXml::Scripts, lfOnly, { 17, 18, 19 });
    REQUIRE(many);
    CHECK(many->records == 6);
    CHECK(many->text.find('\r') == std::string::npos);
    CHECK(many->text.starts_with(lfOnly.substr(0, lfOnly.find("\t</Script2DSounds>"))));
    CHECK(many->text.ends_with("\t</Script2DSounds>\n</Script2DFile>\n"));
    CHECK(many->text.find("GREET_C17</ScriptID>") < many->text.find("GREET_C17_SHORT</ScriptID>"));
    CHECK(many->text.find("GREET_C17_SHORT</ScriptID>") < many->text.find("GREET_C18</ScriptID>"));
    CHECK(many->text.find("GREET_C18_SHORT</ScriptID>") < many->text.find("GREET_C19</ScriptID>"));

    UNSCOPED_INFO("nothing is added unless every retail record is found exactly once");
    CHECK(!extend(probe::AudioXml::None, kScriptsXml, { 17 }));
    CHECK(!extend(probe::AudioXml::Scripts, kScriptsXml, {}));
    CHECK(!extend(probe::AudioXml::Scripts, kScriptsXml, { 16 }));
    CHECK(!extend(probe::AudioXml::Scripts, kScriptsXml, { 17, 20 }));
    CHECK(!extend(probe::AudioXml::Scripts, kDefinesXml, { 17 }));
    CHECK(!extend(probe::AudioXml::Defines, kScriptsXml, { 17 }));
    CHECK(!extend(probe::AudioXml::Scripts, "", { 17 }));
    CHECK(!extend(probe::AudioXml::Scripts, withText(kScriptsXml, "GREET_AME_SHORT", "GREET_ENG_SHORT"), { 17 }));
    CHECK(!extend(probe::AudioXml::Scripts, withText(kScriptsXml, "\t</Script2DSounds>", "\t\t<Script2DSound>\r\n\t\t\t<ScriptID>AS2D_MUSIC_LEADER_GREET_AME</ScriptID>\r\n\t\t</Script2DSound>\r\n\t</Script2DSounds>"), { 17 }));
    CHECK(!extend(probe::AudioXml::Scripts, withText(kScriptsXml, "</Script2DSounds>", "</Script2DSoundList>"), { 17 }));
    CHECK(!extend(probe::AudioXml::Scripts, std::string(kScriptsXml) + "\t</Script2DSounds>\r\n", { 17 }));
    CHECK(!extend(probe::AudioXml::Defines, withText(kDefinesXml, "</SoundDatas>", "</SoundDatas></SoundDatas>"), { 17 }));
    CHECK(!extend(probe::AudioXml::Scripts, withText(kScriptsXml, "<SoundID>SND_AME_LINCOLN_MUSIC</SoundID>", "<SoundID>SND_OTHER</SoundID>"), { 17 }));
    CHECK(!extend(probe::AudioXml::Defines, withText(kDefinesXml, "<Filename>AmericaMusic</Filename>", "<Filename>Other</Filename>"), { 17 }));
    CHECK(!extend(probe::AudioXml::Defines, withText(kDefinesXml, "\t\t</SoundData>\r\n\t\t<SoundData>", "\t\t</SoundData>\t\t<SoundData>"), { 17 }));
    CHECK(!extend(probe::AudioXml::Scripts, "<ScriptID>AS2D_MUSIC_LEADER_GREET_AME</ScriptID>\r\n<ScriptID>AS2D_MUSIC_LEADER_GREET_AME_SHORT</ScriptID>\r\n</Script2DSounds>\r\n", { 17 }));
    CHECK(!extend(probe::AudioXml::Scripts, scriptsOne, { 17 }));
    CHECK(reason.find("already present") != std::string::npos);
    CHECK(extend(probe::AudioXml::Scripts, scriptsOne, { 18 }));
}

TEST_CASE("custom_civilization_voice_xml_extension", "[ctest][custom-civilization-probe]")
{
    auto loaded                          = loadedDefinitions(1);
    loaded[0].definition.voice.stem      = "can92vox";
    loaded[0].definition.voice.code      = "CAN92";
    loaded[0].definition.voice.directory = "voice";
    loaded[0].definition.voice.clips     = { { 1, { 1 } }, { 600, { 2 } }, { 1220, { 3 } } };
    loaded[0].definition.music           = mp3Bytes(1);
    definition::SetLoaded(std::move(loaded));
    const std::array<int32_t, 1> oneCivilization = { 17 };

    const std::string scripts = "<Script3DSounds>\n</Script3DSounds>\n";
    std::string       reason;
    const auto        scriptsExtended = probe::ExtendVoiceAudioXml(probe::AudioXml::VoiceScripts, scripts, oneCivilization, reason);
    REQUIRE(scriptsExtended);
    CHECK(scriptsExtended->records == 3);
    CHECK(scriptsExtended->text.find("AS3D_CAN92_VOX_1") != std::string::npos);
    CHECK(scriptsExtended->text.find("AS3D_CAN92_VOX_600") != std::string::npos);
    CHECK(scriptsExtended->text.find("<iDontPlayMoreThan>1</iDontPlayMoreThan><bDontTriggerDuplicates>1</bDontTriggerDuplicates>") != std::string::npos);
    CHECK(scriptsExtended->text.find("AS3D_CAN92_VOX_1220") != std::string::npos);

    const std::string defines         = "<SoundDatas>\n</SoundDatas>\n";
    const auto        definesExtended = probe::ExtendVoiceAudioXml(probe::AudioXml::VoiceSounds, defines, oneCivilization, reason);
    REQUIRE(definesExtended);
    CHECK(definesExtended->records == 3);
    CHECK(definesExtended->text.find("<SoundID>SND_CAN92_VOX_600</SoundID><Filename>can92vox600</Filename>") != std::string::npos);
    CHECK(definesExtended->text.find("<LoadType>RESIDENT</LoadType><Context1>ALWAYS_LOAD</Context1>") != std::string::npos);
    const auto combined = probe::ExtendAudioDefinesXml(kDefinesXml, oneCivilization, oneCivilization, reason);
    REQUIRE(combined);
    CHECK(combined->records == 5);
    CHECK(combined->text.find("SND_C17_MUSIC") != std::string::npos);
    CHECK(combined->text.find("SND_CAN92_VOX_1") != std::string::npos);
    CHECK(!probe::ExtendVoiceAudioXml(probe::AudioXml::VoiceScripts, scriptsExtended->text, oneCivilization, reason));
    CHECK(reason.find("already present") != std::string::npos);
    const std::array<int32_t, 1> retailCivilization = { 16 };
    CHECK(!probe::ExtendVoiceAudioXml(probe::AudioXml::VoiceScripts, scripts, retailCivilization, reason));
    definition::SetLoaded({});
}

TEST_CASE("custom_civilization_greeting_hooks", "[ctest][custom-civilization-probe]")
{
    // No guest memory here, so every hook leaves its registers alone.
    const auto leavesRegisters = []
    {
        PPCRegister stack = registerWith(0x7000FF00);
        CivProbeGreetingEvent(stack);
        CHECK(stack.u64 == 0x7000FF00);
        PPCRegister name = registerWith(0x40000100);
        PPCRegister text = registerWith(0x40001000);
        CivProbeAudioXml(name, text);
        CHECK(name.u64 == 0x40000100);
        CHECK(text.u64 == 0x40001000);
        PPCRegister exists = registerWith(0x40000200);
        CivProbeGreetingFileExists(exists);
        CHECK(exists.u64 == 0x40000200);
        PPCRegister open = registerWith(0x40000300);
        CivProbeGreetingFileOpen(open);
        CHECK(open.u64 == 0x40000300);
        PPCRegister job = registerWith(0x40000400);
        CivProbeGreetingBytes(job);
        CHECK(job.u64 == 0x40000400);
    };

    definition::SetLoaded({});
    leavesRegisters();
    PPCRegister civilization = registerWith(17);
    CivProbeStandIn82D81F08(civilization);
    CHECK(civilization.s64 == 17);
    CHECK(probe::TakeGreetingCivilization() == 0);

    UNSCOPED_INFO("loaded without music, the stand-in still shows 7 and notes nothing");
    definition::SetLoaded(loadedDefinitions(3));
    CHECK(!definition::AnyMusic());
    leavesRegisters();
    CivProbeStandIn82D81F08(civilization);
    CHECK(civilization.s64 == 7);
    CHECK(probe::TakeGreetingCivilization() == 0);

    UNSCOPED_INFO("the stand-in notes a custom ID with music for the rest of the same call");
    auto withMusic                = loadedDefinitions(3);
    withMusic[0].definition.music = mp3Bytes(1);
    withMusic[2].definition.music = mp3Bytes(1);
    definition::SetLoaded(std::move(withMusic));
    CHECK(definition::AnyMusic());
    CHECK(definition::HasMusic(17));
    CHECK(!definition::HasMusic(18));
    CHECK(definition::HasMusic(19));
    CHECK(!definition::HasMusic(16));
    CHECK(!definition::HasMusic(20));
    for (const int64_t id : { 17, 19 })
    {
        PPCRegister reg = registerWith(static_cast<uint64_t>(id));
        CivProbeStandIn82D81F08(reg);
        CHECK(reg.s64 == 7);
        CHECK(probe::TakeGreetingCivilization() == id);
        CHECK(probe::TakeGreetingCivilization() == 0);
    }
    for (const int64_t id : { 18, 15, 7, 16, 20, -1 })
    {
        PPCRegister reg = registerWith(static_cast<uint64_t>(id));
        CivProbeStandIn82D81F08(reg);
        CHECK(probe::TakeGreetingCivilization() == 0);
    }
    PPCRegister noted = registerWith(17);
    CivProbeStandIn82D81F08(noted);
    PPCRegister other = registerWith(5);
    CivProbeStandIn82D81F08(other);
    CHECK(probe::TakeGreetingCivilization() == 0);
    PPCRegister symbol = registerWith(17);
    CivProbeStandIn82CF887C(symbol);
    CHECK(probe::TakeGreetingCivilization() == 0);

    leavesRegisters();
    PPCRegister again = registerWith(17);
    CivProbeStandIn82D81F08(again);
    PPCRegister stack = registerWith(0x7000FF00);
    CivProbeGreetingEvent(stack);
    CHECK(probe::TakeGreetingCivilization() == 0);
    definition::SetLoaded({});
}

TEST_CASE("custom_civilization_mapping_fingerprint", "[ctest][custom-civilization-probe]")
{
    using definition::IsEmptyFingerprint;
    using definition::MappingFingerprint;

    CHECK(IsEmptyFingerprint(MappingFingerprint({})));
    definition::SetLoaded({});
    CHECK(IsEmptyFingerprint(definition::LoadedFingerprint()));

    auto three                      = loadedDefinitions(3);
    three[0].definition.icon        = { 1, 2, 3 };
    three[0].definition.leaderSmall = { 4, 5 };
    three[0].definition.leaderLarge = { 6 };
    three[1].definition.music       = { 7, 8 };
    const auto base                 = MappingFingerprint(three);
    CHECK_FALSE(IsEmptyFingerprint(base));
    CHECK(MappingFingerprint(three) == base);

    definition::SetLoaded(three);
    CHECK(definition::LoadedFingerprint() == base);
    auto fourth = three;
    fourth.push_back(three[0]);
    definition::SetLoaded(fourth);
    CHECK(definition::LoadedFingerprint() == base);
    definition::SetLoaded({});
    CHECK(IsEmptyFingerprint(definition::LoadedFingerprint()));

    std::vector<definition::Fingerprint> variants;
    const auto                           vary = [&](auto change)
    {
        auto copy = three;
        change(copy);
        variants.push_back(MappingFingerprint(copy));
    };
    vary([](auto& set)
         {
             std::swap(set[0], set[1]);
         });
    vary([](auto& set)
         {
             set.erase(set.begin() + 1);
         });
    vary([](auto& set)
         {
             set.pop_back();
         });
    vary([](auto& set)
         {
             set[1].packageId += "x";
         });
    vary([](auto& set)
         {
             set[1].packageVersion = "1.0.1";
         });
    vary([](auto& set)
         {
             set[1].definition.civilization += "x";
         });
    vary([](auto& set)
         {
             set[1].definition.leader += "x";
         });
    vary([](auto& set)
         {
             set[1].definition.cities[15] += "x";
         });
    vary([](auto& set)
         {
             set[1].definition.colour ^= 1;
         });
    vary([](auto& set)
         {
             set[1].definition.startingBonus += "x";
         });
    vary([](auto& set)
         {
             set[1].definition.specialUnits += "x";
         });
    vary([](auto& set)
         {
             set[1].definition.eraBonuses[2] += "x";
         });
    vary([](auto& set)
         {
             set[0].definition.icon[1] ^= 1;
         });
    vary([](auto& set)
         {
             set[0].definition.leaderSmall[1] ^= 1;
         });
    vary([](auto& set)
         {
             set[0].definition.leaderLarge[0] ^= 1;
         });
    vary([](auto& set)
         {
             set[0].definition.achievementWin = { 9 };
         });
    vary([](auto& set)
         {
             set[1].definition.music[1] ^= 1;
         });
    vary([](auto& set)
         {
             set[1].definition.musicShort = { 7, 8 };
         });
    vary([](auto& set)
         {
             set[1].definition.musicShort = std::exchange(set[1].definition.music, {});
         });
    for (size_t at = 0; at < variants.size(); ++at)
    {
        CHECK(variants[at] != base);
        for (size_t other = at + 1; other < variants.size(); ++other)
        {
            CHECK(variants[at] != variants[other]);
        }
    }

    auto left               = loadedDefinitions(1);
    auto right              = loadedDefinitions(1);
    left[0].packageId       = "ab";
    left[0].packageVersion  = "c";
    right[0].packageId      = "a";
    right[0].packageVersion = "bc";
    CHECK(MappingFingerprint(left) != MappingFingerprint(right));
}

TEST_CASE("custom_civilization_unit_stat_hooks", "[ctest][custom-civilization-probe]")
{
    struct Expected
    {
        const char*                name;
        int64_t                    address;
        std::array<const char*, 3> registers;
    };

    // The hook sits after the zero base attack return, where player, unit type and
    // the running attack sum are intact.
    const std::array<Expected, 2> expected = { {
        { "CivProbeUnitDefense", 0x82CF2224, { "r29", "r30", "r3" } },
        { "CivProbeUnitAttack", 0x82CF2270, { "r28", "r29", "r27" } },
    } };
    const auto                    file     = std::filesystem::path(REREVVED_PROBE_HOOKS_FILE);
    const auto                    table    = toml::parse_file(file.string());
    const auto                    hooks    = table["midasm_hook"].as_array();
    REQUIRE(hooks);
    for (const auto& want : expected)
    {
        INFO(want.name);
        size_t found = 0;
        for (const auto& node : *hooks)
        {
            const auto* hook = node.as_table();
            REQUIRE(hook);
            if ((*hook)["name"].value_or(std::string_view{}) != want.name)
            {
                continue;
            }
            ++found;
            CHECK((*hook)["address"].value_or(int64_t{ 0 }) == want.address);
            const auto* registers = (*hook)["registers"].as_array();
            REQUIRE(registers);
            REQUIRE(registers->size() == want.registers.size());
            for (size_t i = 0; i < want.registers.size(); ++i)
            {
                CHECK(registers->at(i).value_or(std::string_view{}) == want.registers[i]);
            }
        }
        CHECK(found == 1);
    }
}
