#include "custom_civilization_definition.h"
#include "custom_civilization_figure.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <toml++/toml.hpp>

namespace
{

namespace figure     = rerevved::custom_civilization_figure;
namespace definition = rerevved::custom_civilization;

definition::Definition withFigure(std::string_view stem)
{
    definition::Definition result;
    result.leaderFigure = std::string(stem);
    return result;
}

} // namespace

TEST_CASE("custom_civilization_figure_applies_with_its_manifest", "[ctest][custom-civilization-figure]")
{
    std::string asked;
    const auto  holds = [&asked](std::string_view name)
    {
        asked = std::string(name);
        return name == "can_macdonald.xml";
    };

    CHECK(figure::AppliedFigure(withFigure("can_macdonald"), holds) == "can_macdonald");
    CHECK(asked == "can_macdonald.xml");

    // The stand-in stays when the key is absent, without asking the archives.
    asked.clear();
    CHECK(figure::AppliedFigure(withFigure(""), holds).empty());
    CHECK(asked.empty());

    // And when no registered archive holds the manifest.
    CHECK(figure::AppliedFigure(withFigure("can_other"), holds).empty());
    CHECK(asked == "can_other.xml");
    CHECK(figure::AppliedFigure(withFigure("can_macdonald"), [](std::string_view)
                                {
                                    return false;
                                })
              .empty());
}

TEST_CASE("custom_civilization_figure_manifest_for_stem", "[ctest][custom-civilization-figure]")
{
    const std::array<std::string_view, 2> figures = { "can_macdonald", "can_other" };

    CHECK(figure::Manifest("can_macdonald") == "can_macdonald.xml");
    CHECK(figure::ManifestForStem("can_macdonald", figures) == "can_macdonald.xml");
    CHECK(figure::ManifestForStem("can_other", figures) == "can_other.xml");

    // Every other stem keeps its retail manifest.
    for (const std::string_view stem : { "Lincoln", "lincoln", "Caesar", "Genghis Khan", "Cold Barb", "can_macdonal", "can_macdonald2", "Can_Macdonald", "" })
    {
        INFO(stem);
        CHECK_FALSE(figure::ManifestForStem(stem, figures));
    }
    CHECK_FALSE(figure::ManifestForStem("can_macdonald", {}));
    CHECK_FALSE(figure::ManifestForStem("", {}));
}

// The generated call names the function and registers, so the entry must stay.
TEST_CASE("custom_civilization_figure_stem_hook_entry", "[ctest][custom-civilization-figure]")
{
    const auto table = toml::parse_file(std::filesystem::path(REREVVED_PROBE_HOOKS_FILE).string());
    const auto hooks = table["midasm_hook"].as_array();
    REQUIRE(hooks);
    size_t found = 0;
    for (const auto& node : *hooks)
    {
        const auto* hook = node.as_table();
        REQUIRE(hook);
        if ((*hook)["name"].value_or(std::string_view{}) != "CivProbeLeaderStem")
        {
            continue;
        }
        ++found;
        // mr r31,r5 of sub_82CF8868, before the compare that skips the stem switch.
        CHECK((*hook)["address"].value_or(int64_t{ 0 }) == 0x82CF8878);
        const auto* registers = (*hook)["registers"].as_array();
        REQUIRE(registers);
        REQUIRE(registers->size() == 2);
        CHECK(registers->at(0).value_or(std::string_view{}) == "r4");
        CHECK(registers->at(1).value_or(std::string_view{}) == "r5");
    }
    CHECK(found == 1);
}
