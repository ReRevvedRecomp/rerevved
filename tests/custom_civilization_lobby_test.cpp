#include "custom_civilization_definition.h"
#include "custom_civilization_lobby.h"
#include "custom_civilization_probe.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <toml++/toml.hpp>

namespace
{

namespace lobby      = rerevved::custom_civilization_lobby;
namespace definition = rerevved::custom_civilization;
namespace probe      = rerevved::custom_civilization_probe;

int32_t retailNext(int32_t current)
{
    return current >= 0 && current < lobby::kRetailLeaders - 1 ? current + 1 : (current == lobby::kRetailLeaders - 1 ? -1 : 0);
}

int32_t retailPrevious(int32_t current)
{
    return current > -1 && current < lobby::kRetailLeaders ? current - 1 : lobby::kRetailLeaders - 1;
}

std::vector<definition::Loaded> loadedCivilizations(size_t count)
{
    std::vector<definition::Loaded> loaded;
    for (size_t slot = 0; slot < count; ++slot)
    {
        definition::Loaded entry;
        entry.packageId                = "package-" + std::to_string(slot);
        entry.definition.civilization  = "People" + std::to_string(slot);
        entry.definition.leader        = "Leader" + std::to_string(slot);
        entry.definition.startingBonus = "Bonus" + std::to_string(slot);
        loaded.push_back(std::move(entry));
    }
    return loaded;
}

std::vector<int32_t> domain(size_t count)
{
    std::vector<int32_t> choices = { -1 };
    for (int32_t leader = 0; leader < lobby::kRetailLeaders; ++leader)
    {
        choices.push_back(leader);
    }
    for (size_t slot = 0; slot < count; ++slot)
    {
        choices.push_back(definition::kFirstCustomCivilization + static_cast<int32_t>(slot));
    }
    return choices;
}

} // namespace

TEST_CASE("Lobby cycle visits -1, 0 to 15, then the loaded IDs", "[ctest][custom-civilization-lobby]")
{
    for (size_t count = 0; count <= definition::kMaxCustomCivilizations; ++count)
    {
        const std::vector<int32_t> choices = domain(count);
        for (size_t at = 0; at < choices.size(); ++at)
        {
            const int32_t current  = choices[at];
            const int32_t expected = choices[(at + 1) % choices.size()];
            CHECK(lobby::NextChoice(current, retailNext(current), count) == expected);
            const int32_t before = choices[(at + choices.size() - 1) % choices.size()];
            CHECK(lobby::PreviousChoice(current, retailPrevious(current), count) == before);
        }
        for (int32_t current = -2; current <= 22; ++current)
        {
            CHECK(lobby::NextChoice(current, retailNext(current), count) != 16);
            CHECK(lobby::PreviousChoice(current, retailPrevious(current), count) != 16);
        }
    }
}

TEST_CASE("Lobby cycle leaves every choice outside the extension to the guest", "[ctest][custom-civilization-lobby]")
{
    for (int32_t current = -3; current <= 25; ++current)
    {
        CHECK(lobby::NextChoice(current, 1234, 0) == 1234);
        CHECK(lobby::PreviousChoice(current, -1234, 0) == -1234);
    }
    for (const int32_t current : { -5, 16, 20, 21, 99 })
    {
        CHECK(lobby::NextChoice(current, 7, 2) == 7);
        CHECK(lobby::PreviousChoice(current, 9, 2) == 9);
    }
    for (int32_t current = 0; current < lobby::kRetailLeaders - 1; ++current)
    {
        CHECK(lobby::NextChoice(current, 500 + current, 3) == 500 + current);
    }
    for (int32_t current = 1; current < lobby::kRetailLeaders; ++current)
    {
        CHECK(lobby::PreviousChoice(current, 500 + current, 3) == 500 + current);
    }
    CHECK(lobby::NextChoice(15, 4, definition::kMaxCustomCivilizations + 1) == 4);
    CHECK(lobby::PreviousChoice(-1, 4, definition::kMaxCustomCivilizations + 1) == 4);
}

void rightFrom(uint64_t key, int64_t choice, int64_t pick, PPCRegister& candidate)
{
    PPCRegister keyRegister{};
    PPCRegister choiceRegister{};
    keyRegister.u64    = key;
    choiceRegister.s64 = choice;
    candidate.s64      = pick;
    CivLobbyNextChoice(choiceRegister, candidate);
    CHECK(keyRegister.u64 == key);
    CHECK(choiceRegister.s64 == choice);
}

void leftFrom(uint64_t key, int64_t choice, int64_t pick, PPCRegister& candidate)
{
    PPCRegister keyRegister{};
    PPCRegister choiceRegister{};
    keyRegister.u64    = key;
    choiceRegister.s64 = choice;
    candidate.s64      = pick;
    CivLobbyPreviousChoice(choiceRegister, candidate);
    CHECK(keyRegister.u64 == key);
    CHECK(choiceRegister.s64 == choice);
}

TEST_CASE("Lobby cycle hooks rewrite only the candidate, with a civilization loaded and the movie patched", "[ctest][custom-civilization-lobby]")
{
    PPCRegister candidate{};

    lobby::SetStagingMoviePatched(false);
    definition::SetLoaded({});
    rightFrom(0, 15, 16, candidate);
    CHECK(candidate.s64 == 16);

    definition::SetLoaded(loadedCivilizations(2));
    rightFrom(0, 15, 16, candidate);
    CHECK(candidate.s64 == 16);
    leftFrom(0, -1, -2, candidate);
    CHECK(candidate.s64 == -2);

    definition::SetLoaded({});
    lobby::SetStagingMoviePatched(true);
    rightFrom(0, 15, 16, candidate);
    CHECK(candidate.s64 == 16);

    definition::SetLoaded(loadedCivilizations(2));
    // Key 0 with choice 15: right gives 17, though the key itself is 0.
    rightFrom(0, 15, 16, candidate);
    CHECK(candidate.s64 == 17);
    rightFrom(1, 17, 18, candidate);
    CHECK(candidate.s64 == 18);
    rightFrom(2, 18, 19, candidate);
    CHECK(candidate.s64 == -1);
    // A register loaded from memory is zero extended.
    leftFrom(0, 0xFFFFFFFFu, -2, candidate);
    CHECK(candidate.s64 == 18);
    leftFrom(0, 17, 16, candidate);
    CHECK(candidate.s64 == 15);
    leftFrom(0, 18, 17, candidate);
    CHECK(candidate.s64 == 17);
    rightFrom(15, 3, 4, candidate);
    CHECK(candidate.s64 == 4);
    leftFrom(15, 3, 2, candidate);
    CHECK(candidate.s64 == 2);

    lobby::SetStagingMoviePatched(false);
    definition::SetLoaded({});
}

TEST_CASE("Lobby cycle hooks are given the choice register, not the lookup key", "[ctest][custom-civilization-lobby]")
{
    const auto file  = std::filesystem::path(REREVVED_PROBE_HOOKS_FILE);
    const auto table = toml::parse_file(file.string());
    const auto hooks = table["midasm_hook"].as_array();
    REQUIRE(hooks);
    size_t found = 0;
    for (const auto& node : *hooks)
    {
        const auto* hook = node.as_table();
        REQUIRE(hook);
        const auto name = (*hook)["name"].value_or(std::string_view{});
        if (name != "CivLobbyNextChoice" && name != "CivLobbyPreviousChoice")
        {
            continue;
        }
        ++found;
        const auto* registers = (*hook)["registers"].as_array();
        REQUIRE(registers);
        REQUIRE(registers->size() == 2);
        CHECK(registers->at(0).value_or(std::string_view{}) == "r3");
        CHECK(registers->at(1).value_or(std::string_view{}) == "r4");
        CHECK((*hook)["address"].value_or(int64_t{ 0 }) == (name == "CivLobbyNextChoice" ? 0x82E4C5C0 : 0x82E4C658));
    }
    CHECK(found == 2);
}

TEST_CASE("A peer's choice reaches guest state only when this peer can represent it", "[ctest][custom-civilization-lobby]")
{
    for (size_t loaded = 0; loaded <= definition::kMaxCustomCivilizations; ++loaded)
    {
        for (int32_t value = -5; value <= 25; ++value)
        {
            const auto    choices = domain(loaded);
            const bool    offered = std::ranges::find(choices, value) != choices.end();
            const int32_t kept    = lobby::AcceptedPeerChoice(value, loaded);
            CHECK(kept == (offered ? value : lobby::kRandomChoice));
        }
        CHECK(lobby::AcceptedPeerChoice(16, loaded) == lobby::kRandomChoice);
    }
    // Sign-extended or garbled words.
    for (const int32_t value : { INT32_MIN, INT32_MAX, -2, 0x10000011, -0x7FFFFFEF })
    {
        CHECK(lobby::AcceptedPeerChoice(value, 3) == lobby::kRandomChoice);
    }
    CHECK(lobby::AcceptedPeerChoice(20, 99) == lobby::kRandomChoice);
    for (int32_t value = -1; value < lobby::kRetailLeaders; ++value)
    {
        CHECK(lobby::AcceptedPeerChoice(value, 0) == value);
    }
}

TEST_CASE("The receive guards read the message register at the sites after the prologue", "[ctest][custom-civilization-lobby]")
{
    const auto file  = std::filesystem::path(REREVVED_PROBE_HOOKS_FILE);
    const auto table = toml::parse_file(file.string());
    const auto hooks = table["midasm_hook"].as_array();
    REQUIRE(hooks);
    size_t found = 0;
    for (const auto& node : *hooks)
    {
        const auto* hook = node.as_table();
        REQUIRE(hook);
        const auto name = (*hook)["name"].value_or(std::string_view{});
        if (name != "CivLobbyGuardChoice" && name != "CivLobbyGuardSetupChoice")
        {
            continue;
        }
        ++found;
        const auto* registers = (*hook)["registers"].as_array();
        REQUIRE(registers);
        REQUIRE(registers->size() == 1);
        CHECK(registers->at(0).value_or(std::string_view{}) == "r31");
        CHECK((*hook)["address"].value_or(int64_t{ 0 }) == (name == "CivLobbyGuardChoice" ? 0x82D91738 : 0x82D91AC0));
        CHECK_FALSE((*hook)["jump_address_on_true"]);
    }
    CHECK(found == 2);
}

TEST_CASE("Lobby row text names the civilization and the leader", "[ctest][custom-civilization-lobby]")
{
    const auto loaded = loadedCivilizations(1);
    CHECK(lobby::RowText(loaded[0].definition) == "The People0");
}

TEST_CASE("Guest string image has the layout the guest string readers use", "[ctest][custom-civilization-lobby]")
{
    const uint32_t address = 0x40001000;
    const auto     image   = lobby::GuestStringImage(address, "Bonus");
    REQUIRE(image.size() == lobby::GuestStringSize(5));
    const auto word = [&image](size_t at)
    {
        return (uint32_t{ image[at] } << 24) | (uint32_t{ image[at + 1] } << 16) | (uint32_t{ image[at + 2] } << 8) | uint32_t{ image[at + 3] };
    };
    CHECK(word(lobby::kStringCellOffset) == address + lobby::kStringCharsOffset);
    CHECK(lobby::kStringCharsOffset == lobby::kStringRepOffset + 16);
    // Flag word that stops the guest freeing the rep, then capacity and length.
    CHECK(word(lobby::kStringRepOffset) == 0);
    CHECK(word(lobby::kStringRepOffset + 4) == 1);
    CHECK(word(lobby::kStringRepOffset + 8) == 6);
    CHECK(word(lobby::kStringCharsOffset - 4) == 5);
    CHECK(std::string(image.begin() + lobby::kStringCharsOffset, image.end() - 1) == "Bonus");
    CHECK(image.back() == 0);
    CHECK(lobby::GuestStringImage(address, "").size() == lobby::kStringCharsOffset + 1);
}

namespace
{

std::vector<int32_t> heldBy(const lobby::GameStart& start)
{
    std::array<int32_t, definition::kMaxCustomCivilizations> ids{};
    const size_t                                             count = lobby::HeldCustomCivilizations(start, ids);
    return { ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(count) };
}

lobby::GameStart networkStart(std::span<const int32_t> slots, uint32_t humanMask = 0b11, size_t loaded = 3)
{
    return { true, humanMask, loaded, slots };
}

} // namespace

TEST_CASE("A lobby game installs the colour of each custom ID a human holds", "[ctest][custom-civilization-lobby]")
{
    const std::array<int32_t, 8> same = { 17, 4, -1, -1, -1, -1, 16, -1 };
    CHECK(heldBy(networkStart(same)) == std::vector<int32_t>{ 17 });

    const std::array<int32_t, 8> two = { 19, 17, -1, -1, -1, -1, 16, -1 };
    CHECK(heldBy(networkStart(two)) == std::vector<int32_t>{ 17, 19 });
    const std::array<int32_t, 8> joiner = { 3, 18, -1, -1, -1, -1, 16, -1 };
    CHECK(heldBy(networkStart(joiner)) == std::vector<int32_t>{ 18 });

    const std::array<int32_t, 8> twice = { 18, 18, 0, 15, 16, -1, 16, -1 };
    CHECK(heldBy(networkStart(twice, 0b1111)) == std::vector<int32_t>{ 18 });
    const std::array<int32_t, 8> retail = { 0, 15, 16, -1, -2, 20, 99, INT32_MIN };
    CHECK(heldBy(networkStart(retail, 0xFF)).empty());

    const std::array<int32_t, 8> last = { -1, -1, -1, -1, -1, -1, -1, 19 };
    CHECK(heldBy(networkStart(last, 0xFF)) == std::vector<int32_t>{ 19 });
}

TEST_CASE("A lobby game's colour install skips AI slots, unloaded IDs and games that are not network games", "[ctest][custom-civilization-lobby]")
{
    // An AI slot that still holds a word from an earlier game is not a human.
    const std::array<int32_t, 8> staleAi = { 4, 17, 18, -1, -1, -1, 16, -1 };
    CHECK(heldBy(networkStart(staleAi, 0b11)) == std::vector<int32_t>{ 17 });
    CHECK(heldBy(networkStart(staleAi, 0b101)) == std::vector<int32_t>{ 18 });
    CHECK(heldBy(networkStart(staleAi, 0b1)).empty());
    CHECK(heldBy(networkStart(staleAi, 0)).empty());
    const std::array<int32_t, 8> staleAll = { 17, 18, 19, 17, 18, 19, 16, 17 };
    CHECK(heldBy(networkStart(staleAll, 0)).empty());
    CHECK(heldBy(networkStart(staleAll, 0xFFFFFF80u)) == std::vector<int32_t>{ 17 });
    CHECK(heldBy(networkStart(staleAll, 0b101)) == std::vector<int32_t>{ 17, 19 });

    const std::array<int32_t, 8> all = { 17, 18, 19, -1, -1, -1, 16, -1 };
    CHECK(heldBy(networkStart(all, 0b111, 3)) == std::vector<int32_t>{ 17, 18, 19 });
    CHECK(heldBy(networkStart(all, 0b111, 2)) == std::vector<int32_t>{ 17, 18 });
    CHECK(heldBy(networkStart(all, 0b111, 1)) == std::vector<int32_t>{ 17 });
    CHECK(heldBy(networkStart(all, 0b111, 0)).empty());
    CHECK(heldBy(networkStart(all, 0b111, 99)) == std::vector<int32_t>{ 17, 18, 19 });

    CHECK(heldBy({ false, 1, 3, all }).empty());
    CHECK(heldBy({ false, 0, 3, all }).empty());
    CHECK(heldBy({ false, 0xFF, 3, all }).empty());
    CHECK(heldBy(networkStart({}, 0xFF)).empty());
}

TEST_CASE("Single-player assignments refuse a network game whatever the guest state", "[ctest][custom-civilization-lobby]")
{
    const std::array<int32_t, 8> slots = { 4, -1, -1, -1, -1, -1, -1, -1 };
    for (uint32_t mask : { 0u, 1u, 2u, 3u, 0x81u, 0xFFu })
    {
        CHECK_FALSE(probe::ShouldAssignLocalHuman(mask, true));
        for (int32_t player = -1; player <= 8; ++player)
        {
            const probe::AiDraw draw{ player, 5, mask, true, false, 0, 3, slots };
            for (const int32_t mode : { probe::kAiNever, probe::kAiDraw, probe::kAiEvery })
            {
                for (const uint32_t state : { 0u, 0x00100000u, 0x12340000u, 0xFFFF0000u })
                {
                    CHECK_FALSE(probe::AiCivilizationFor(mode, draw, state));
                }
            }
        }
    }
    const std::array<int32_t, 17> pool = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    for (uint32_t state = 0; state < 500; ++state)
    {
        const probe::HumanRandomDraw draw{ true, false, 3, pool, {} };
        CHECK_FALSE(probe::HumanRandomCivilization(draw, state * 0x01010101u, state));
    }
}

TEST_CASE("One setup hook serves single player and network games", "[ctest][custom-civilization-lobby]")
{
    const auto file  = std::filesystem::path(REREVVED_PROBE_HOOKS_FILE);
    const auto table = toml::parse_file(file.string());
    const auto hooks = table["midasm_hook"].as_array();
    REQUIRE(hooks);
    size_t found = 0;
    for (const auto& node : *hooks)
    {
        const auto* hook = node.as_table();
        REQUIRE(hook);
        if ((*hook)["address"].value_or(int64_t{ 0 }) != 0x82D22CA4)
        {
            continue;
        }
        ++found;
        CHECK((*hook)["name"].value_or(std::string_view{}) == "CivLobbySetup");
        CHECK_FALSE((*hook)["registers"]);
        CHECK_FALSE((*hook)["jump_address_on_true"]);
    }
    CHECK(found == 1);
}

namespace
{

constexpr std::array<int32_t, 16> kRetailPool = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };

lobby::RandomDraw randomFor(uint32_t player, double draw, size_t loaded = 3)
{
    return { true, false, loaded, player, kRetailPool, draw };
}

// The pick of sub_82D7ED10 over the retail pool: (5 * player + floor(draw * n)) mod n.
int32_t guestPick(uint32_t player, double draw)
{
    const size_t size = kRetailPool.size();
    return kRetailPool[(5 * player + static_cast<size_t>(draw * static_cast<double>(size))) % size];
}

} // namespace

TEST_CASE("A draw selects the pool entry the guest formula selects", "[ctest][custom-civilization-lobby]")
{
    for (uint32_t player = 0; player < 8; ++player)
    {
        for (int step = 0; step < 1000; ++step)
        {
            const double draw = step / 1000.0;
            CHECK(kRetailPool[lobby::RandomPoolIndex(kRetailPool.size(), player, draw)] == guestPick(player, draw));
        }
    }
    CHECK(lobby::RandomPoolIndex(19, 0, 0.0) == 0);
    CHECK(lobby::RandomPoolIndex(19, 0, 15.5 / 19) == 15);
    CHECK(lobby::RandomPoolIndex(19, 0, 16.5 / 19) == 16);
    CHECK(lobby::RandomPoolIndex(19, 0, 18.5 / 19) == 18);
    CHECK(lobby::RandomPoolIndex(19, 1, 0.0) == 5);
    CHECK(lobby::RandomPoolIndex(19, 4, 0.0) == 1);
    CHECK(lobby::RandomPoolIndex(19, 0, 1.0) == 18);
    CHECK(lobby::RandomPoolIndex(19, 0, -0.5) == 0);
    CHECK(lobby::RandomPoolIndex(19, 0, 2.0) == 18);
    CHECK(lobby::RandomPoolIndex(0, 3, 0.5) == 0);
}

TEST_CASE("Every pool entry has the same share of the draws", "[ctest][custom-civilization-lobby]")
{
    for (size_t loaded = 1; loaded <= definition::kMaxCustomCivilizations; ++loaded)
    {
        const size_t     total = kRetailPool.size() + loaded;
        std::vector<int> hits(64, 0);
        for (size_t step = 0; step < total * 50; ++step)
        {
            const double draw   = (static_cast<double>(step) + 0.5) / static_cast<double>(total * 50);
            const auto   chosen = lobby::ResolveRandom(randomFor(3, draw, loaded));
            REQUIRE(chosen);
            ++hits[static_cast<size_t>(*chosen)];
        }
        for (int32_t civilization = 0; civilization < lobby::kRetailLeaders; ++civilization)
        {
            CHECK(hits[static_cast<size_t>(civilization)] == 50);
        }
        for (size_t slot = 0; slot < loaded; ++slot)
        {
            CHECK(hits[static_cast<size_t>(definition::kFirstCustomCivilization) + slot] == 50);
        }
        CHECK(hits[16] == 0);
    }
}

TEST_CASE("The guest pick stands unless a custom ID can be drawn", "[ctest][custom-civilization-lobby]")
{
    for (uint32_t player = 0; player < 8; ++player)
    {
        for (int step = 0; step < 200; ++step)
        {
            const double draw = step / 200.0;
            CHECK_FALSE(lobby::ResolveRandom(randomFor(player, draw, 0)));
            lobby::RandomDraw single = randomFor(player, draw);
            single.networkGame       = false;
            CHECK_FALSE(lobby::ResolveRandom(single));
            lobby::RandomDraw scenario = randomFor(player, draw);
            scenario.scenario          = true;
            CHECK_FALSE(lobby::ResolveRandom(scenario));
            lobby::RandomDraw empty = randomFor(player, draw);
            empty.pool              = {};
            CHECK_FALSE(lobby::ResolveRandom(empty));
        }
    }
}

TEST_CASE("Two Random humans never take the same civilization", "[ctest][custom-civilization-lobby]")
{
    for (size_t loaded = 1; loaded <= definition::kMaxCustomCivilizations; ++loaded)
    {
        for (uint32_t first = 0; first < 8; ++first)
        {
            for (uint32_t second = first + 1; second < 8; ++second)
            {
                for (int step = 0; step < 500; ++step)
                {
                    const double draw = step / 500.0;
                    const auto   a    = lobby::ResolveRandom(randomFor(first, draw, loaded));
                    const auto   b    = lobby::ResolveRandom(randomFor(second, draw, loaded));
                    REQUIRE(a);
                    REQUIRE(b);
                    CHECK(*a != *b);
                }
            }
        }
    }
}

TEST_CASE("A drawn custom ID is installed like an explicit pick", "[ctest][custom-civilization-lobby]")
{
    const std::array<int32_t, 8> open  = { -1, 4, -1, -1, -1, -1, 16, -1 };
    const auto                   drawn = lobby::ResolveRandom(randomFor(0, 17.5 / 19));
    REQUIRE(drawn);
    REQUIRE(*drawn >= definition::kFirstCustomCivilization);
    std::array<int32_t, 8> words = open;
    words[0]                     = *drawn;
    CHECK(heldBy(networkStart(words, 0b11)) == std::vector<int32_t>{ *drawn });
}

TEST_CASE("The Random hook sits at the pick and reads the setup registers", "[ctest][custom-civilization-lobby]")
{
    const auto file  = std::filesystem::path(REREVVED_PROBE_HOOKS_FILE);
    const auto table = toml::parse_file(file.string());
    const auto hooks = table["midasm_hook"].as_array();
    REQUIRE(hooks);
    size_t found = 0;
    for (const auto& node : *hooks)
    {
        const auto* hook = node.as_table();
        REQUIRE(hook);
        if ((*hook)["name"].value_or(std::string_view{}) != "CivLobbyRandomChoice")
        {
            continue;
        }
        ++found;
        CHECK((*hook)["address"].value_or(int64_t{ 0 }) == 0x82D7EE48);
        CHECK_FALSE((*hook)["jump_address_on_true"]);
        const auto* registers = (*hook)["registers"].as_array();
        REQUIRE(registers);
        std::vector<std::string> names;
        for (const auto& name : *registers)
        {
            names.push_back(name.value_or(std::string{}));
        }
        CHECK(names == std::vector<std::string>{ "r1", "r30", "r28", "r31", "r11", "f1" });
    }
    CHECK(found == 1);
}
