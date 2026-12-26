#include "host_settings.h"

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

TEST_CASE("host_settings_raging_requires_capital_grace", "[ctest][host-settings]")
{
    using namespace rerevved::host_settings;
    HostSettings settings;
    auto         bytes = Encode(settings);
    CHECK((bytes[4] & 0x21) == 0);
    REQUIRE(Decode(bytes));
    settings.ragingBarbarians = true;
    bytes                     = Encode(settings);
    CHECK((bytes[4] & 0x21) == 0x21);
    REQUIRE(Decode(bytes));
    CHECK(Decode(bytes)->ragingBarbarians);
    bytes[4] &= ~uint8_t{ 0x20 };
    CHECK_FALSE(Decode(bytes)); // Raging without capital grace.
    bytes[4] ^= 0x21;
    CHECK_FALSE(Decode(bytes)); // Capital grace without Raging.
    bytes = Encode(settings);
    bytes[4] |= 0x80;
    CHECK_FALSE(Decode(bytes));
}

namespace
{

using namespace rerevved::host_settings;
using rex::session_data::State;
using rex::session_data::Status;

bool sameMods(const std::vector<ModRef>& left, const std::vector<ModRef>& right)
{
    if (left.size() != right.size())
    {
        return false;
    }
    for (size_t index = 0; index < left.size(); ++index)
    {
        if (left[index].id != right[index].id || left[index].version != right[index].version ||
            left[index].displayName != right[index].displayName)
        {
            return false;
        }
    }
    return true;
}

HostSettings sample()
{
    HostSettings settings;
    settings.aiCivilizations = 2;
    settings.mods            = { { "hills_production", "1.2.0", "Hills Production" },
                                 { "keshik_movement", "0.4.1", "Keshik Movement" } };
    return settings;
}

void testRoundTrip()
{
    const auto bytes = Encode(sample());
    UNSCOPED_INFO("the encoding fits the channel");
    CHECK(bytes.size() <= rex::session_data::kMaxBytes);
    UNSCOPED_INFO("the first byte is the format version");
    CHECK(bytes[0] == 11);

    const auto decoded = Decode(bytes);
    UNSCOPED_INFO("an encoding decodes");
    CHECK(decoded.has_value());
    if (!decoded)
    {
        return;
    }
    UNSCOPED_INFO("ai_civilizations round trips");
    CHECK(decoded->aiCivilizations == 2);
    UNSCOPED_INFO("a short list is not truncated");
    CHECK(!decoded->modsTruncated);
    UNSCOPED_INFO("mods round trip");
    CHECK(sameMods(decoded->mods, sample().mods));

    const auto empty = Decode(Encode(HostSettings{ 0, {}, false }));
    UNSCOPED_INFO("no mods and no AI round trips");
    CHECK((empty && empty->aiCivilizations == 0 && empty->mods.empty()));
}

void testOrderIsDeterministic()
{
    HostSettings shuffled = sample();
    std::swap(shuffled.mods[0], shuffled.mods[1]);
    shuffled.mods[0].order = 1;
    UNSCOPED_INFO("explicit orders make the list position irrelevant");
    CHECK(Encode(shuffled) == Encode(sample()));

    HostSettings reordered  = sample();
    reordered.mods[0].order = 7;
    reordered.mods[1].order = 3;
    const auto decoded      = Decode(Encode(reordered));
    UNSCOPED_INFO("load order round trips as ranks");
    CHECK((decoded && decoded->mods.size() == 2 && decoded->mods[0].id == "hills_production" && decoded->mods[0].order == 1 &&
           decoded->mods[1].order == 0));
    UNSCOPED_INFO("load order changes the bytes");
    CHECK(Encode(reordered) != Encode(sample()));

    HostSettings doubled = sample();
    doubled.mods.push_back(doubled.mods[0]);
    UNSCOPED_INFO("a repeated id is encoded once");
    CHECK(Encode(doubled) == Encode(sample()));
}

void testClamping()
{
    CHECK(HostSettings{}.aiCivilizations == 4);
    for (const int32_t selected : { 5, 6 })
    {
        CHECK(Decode(Encode(HostSettings{ selected, {}, false }))->aiCivilizations == selected);
    }
    HostSettings high    = sample();
    high.aiCivilizations = 9;
    HostSettings low     = sample();
    low.aiCivilizations  = -3;
    UNSCOPED_INFO("an encoded value above 6 becomes 6");
    CHECK(Decode(Encode(high))->aiCivilizations == 6);
    UNSCOPED_INFO("a negative encoded value becomes 0");
    CHECK(Decode(Encode(low))->aiCivilizations == 0);

    auto bytes = Encode(sample());
    bytes[1]   = 200;
    UNSCOPED_INFO("a noncanonical received AI count is rejected");
    CHECK(!Decode(bytes));
}

void testTruncation()
{
    HostSettings many;
    many.aiCivilizations = 3;
    for (int index = 0; index < 100; ++index)
    {
        std::string id = "mod_" + std::string(index < 10 ? "0" : "") + std::to_string(index);
        many.mods.push_back({ id, "1.0.0", "A Mod Display Name" });
    }
    const auto bytes = Encode(many);
    UNSCOPED_INFO("a long list is cut to fit the channel");
    CHECK(bytes.size() <= rex::session_data::kMaxBytes);

    const auto decoded = Decode(bytes);
    UNSCOPED_INFO("a cut list decodes");
    CHECK(decoded.has_value());
    if (!decoded)
    {
        return;
    }
    UNSCOPED_INFO("a cut list is marked truncated");
    CHECK(decoded->modsTruncated);
    UNSCOPED_INFO("a cut list keeps a prefix");
    REQUIRE((!decoded->mods.empty() && decoded->mods.size() < many.mods.size()));
    UNSCOPED_INFO("the cut keeps the lowest ids");
    CHECK(decoded->mods.front().id == "mod_00");
    UNSCOPED_INFO("a cut list encodes the same way twice");
    CHECK(Encode(many) == bytes);

    HostSettings wide = sample();
    wide.mods.push_back({ "zzz", std::string(300, 'v'), "Too Wide" });
    const auto wideDecoded = Decode(Encode(wide));
    UNSCOPED_INFO("a mod whose field cannot be encoded is dropped and marked truncated");
    CHECK((wideDecoded && wideDecoded->modsTruncated && wideDecoded->mods.size() == 2));
}

void testRejection()
{
    const auto good = Encode(sample());

    UNSCOPED_INFO("empty input is rejected");
    CHECK(!Decode(std::span<const uint8_t>{}).has_value());
    UNSCOPED_INFO("a short header is rejected");
    CHECK(!Decode(std::vector<uint8_t>{ 1, 2, 0 }).has_value());

    auto version = good;
    version[0]   = 12;
    UNSCOPED_INFO("an unknown version is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 10;
    UNSCOPED_INFO("the version 10 payload from a four-human free-for-all build is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 9;
    UNSCOPED_INFO("the version 9 payload without load order ranks is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 8;
    UNSCOPED_INFO("the version 8 payload without a technology cost is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 7;
    UNSCOPED_INFO("the version 7 payload without a unit movement is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 3;
    UNSCOPED_INFO("version 3 is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 6;
    UNSCOPED_INFO("the version 6 payload without a spaceship scene skip is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 5;
    UNSCOPED_INFO("the version 5 payload without an AI difficulty is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 4;
    UNSCOPED_INFO("the version 4 payload without a starting era is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 2;
    UNSCOPED_INFO("the version 2 payload without a turn limit is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 1;
    UNSCOPED_INFO("the released version 1 payload is rejected");
    CHECK(!Decode(version).has_value());
    version[0] = 0;
    UNSCOPED_INFO("version 0 is rejected");
    CHECK(!Decode(version).has_value());

    auto flags = good;
    flags[2]   = 0x02;
    UNSCOPED_INFO("a reserved flag bit is rejected");
    CHECK(!Decode(flags).has_value());

    for (size_t length = 4; length < good.size(); ++length)
    {
        const std::vector<uint8_t> cut(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(length));
        UNSCOPED_INFO("every cut-short encoding is rejected");
        CHECK(!Decode(cut).has_value());
    }

    auto trailing = good;
    trailing.push_back(0);
    UNSCOPED_INFO("trailing bytes are rejected");
    CHECK(!Decode(trailing).has_value());

    auto count = good;
    count[3]   = 3;
    UNSCOPED_INFO("a count above the entries is rejected");
    CHECK(!Decode(count).has_value());

    HostSettings unsorted;
    unsorted.mods = { { "b", "1", "" }, { "a", "1", "" } };
    UNSCOPED_INFO("the encoder always sorts");
    CHECK(Decode(Encode(unsorted)).has_value());
    auto swapped = Encode(unsorted);
    std::swap(swapped[28], swapped[34]);
    UNSCOPED_INFO("mods out of id order are rejected");
    CHECK(!Decode(swapped).has_value());

    // Each entry here is six bytes; its rank is the last.
    auto ranks = Encode(unsorted);
    REQUIRE((ranks.size() == 39 && ranks[32] == 1 && ranks[38] == 0));
    ranks[38] = 1;
    UNSCOPED_INFO("a repeated rank is rejected");
    CHECK(!Decode(ranks).has_value());
    ranks[38] = 2;
    UNSCOPED_INFO("a rank past the count is rejected");
    CHECK(!Decode(ranks).has_value());
}

void testMismatch()
{
    const std::vector<ModRef> host = { { "hills_production", "1.0", "Hills Production" },
                                       { "keshik_movement", "1.0", "Keshik Movement" } };

    UNSCOPED_INFO("equal lists have no mismatch");
    CHECK(DescribeModMismatch(host, host).empty());
    UNSCOPED_INFO("no mods on either side have no mismatch");
    CHECK(DescribeModMismatch({}, {}).empty());

    const std::vector<ModRef> reversed = { host[1], host[0] };
    UNSCOPED_INFO("list order is not a mismatch");
    CHECK(DescribeModMismatch(host, reversed).empty());

    std::vector<ModRef> renamed = host;
    renamed[0].displayName      = "Another Name";
    UNSCOPED_INFO("a display name is not a mismatch");
    CHECK(DescribeModMismatch(host, renamed).empty());

    UNSCOPED_INFO("a mod missing on the peer names it");
    CHECK(DescribeModMismatch(host, { host[1] }) == "Hills Production: host on, you off");
    UNSCOPED_INFO("a mod extra on the peer names it");
    CHECK(DescribeModMismatch({ host[1] }, host) == "Hills Production: host off, you on");

    std::vector<ModRef> older = host;
    older[1].version          = "0.9";
    UNSCOPED_INFO("a version difference names it");
    CHECK(DescribeModMismatch(host, older) == "Keshik Movement: different version");

    UNSCOPED_INFO("several differences are listed by id");
    CHECK(DescribeModMismatch(host, {}) == "Hills Production: host on, you off. Keshik Movement: host on, you off");

    const std::vector<ModRef> hostWithoutNames = { { "hills_production", "1.0", "" } };
    UNSCOPED_INFO("a mod without a display name shows its id");
    CHECK(DescribeModMismatch(hostWithoutNames, {}) == "hills_production: host on, you off");
    UNSCOPED_INFO("a missing display name on one side is not a mismatch");
    CHECK(DescribeModMismatch(hostWithoutNames, { { "hills_production", "1.0", "Hills Production" } }).empty());

    UNSCOPED_INFO("a truncated host list hides peer-only mods but says it was not fully checked");
    CHECK(DescribeModMismatch({ host[1] }, host, true) == "The host's full mod list could not be checked");
    UNSCOPED_INFO("matching retained mods on a truncated host list still say it was not fully checked");
    CHECK(DescribeModMismatch(host, host, true) == "The host's full mod list could not be checked");
    UNSCOPED_INFO("a truncated host list reports host-only mods and the unchecked note");
    CHECK(DescribeModMismatch(host, { host[1] }, true) ==
          "Hills Production: host on, you off. The host's full mod list could not be checked");
    UNSCOPED_INFO("a complete matching host list says nothing");
    CHECK(DescribeModMismatch(host, host, false).empty());

    std::vector<ModRef> many;
    for (const char* id : { "a", "b", "c", "d", "e", "f" })
    {
        many.push_back({ id, "1", "" });
    }
    UNSCOPED_INFO("a long list of differences is cut");
    CHECK(DescribeModMismatch(many, {}) == "a: host on, you off. b: host on, you off. c: host on, you off. "
                                           "d: host on, you off. 2 more mods differ");
}

void testLocalMods()
{
    UNSCOPED_INFO("no mods are published at first");
    CHECK(LocalModSnapshotForSettings().mods.empty());
    LocalModSnapshot identities;
    identities.mods = sample().mods;
    PublishLocalModSnapshot(identities);
    UNSCOPED_INFO("published mods are returned");
    CHECK(sameMods(LocalModSnapshotForSettings().mods, sample().mods));
    LocalModSnapshot verified;
    verified.mods               = sample().mods;
    verified.rulesDigestPresent = true;
    verified.rulesDigest.fill(7);
    PublishLocalModSnapshot(verified);
    const auto retained = LocalModSnapshotForSettings();
    CHECK(sameMods(retained.mods, verified.mods));
    CHECK(retained.rulesDigestPresent);
    CHECK(retained.rulesDigest == verified.rulesDigest);
    InvalidateLocalModSnapshot();
    CHECK_FALSE(LocalModSnapshotForSettings().complete);
    CHECK(retained.complete);
    PublishLocalModSnapshot({});
    UNSCOPED_INFO("a later publish replaces the snapshot");
    CHECK(LocalModSnapshotForSettings().mods.empty());
    const auto replaced = LocalModSnapshotForSettings();
    CHECK(!replaced.rulesDigestPresent);
    CHECK((replaced.rulesDigest == std::array<uint8_t, 32>{}));
    CHECK(sameMods(retained.mods, verified.mods));
    CHECK(retained.rulesDigest == verified.rulesDigest);
}

Status statusWith(State state, const std::vector<uint8_t>& bytes)
{
    Status status;
    status.state      = state;
    status.bytes      = bytes;
    status.game_ready = state == State::kHost || state == State::kReceived;
    return status;
}

} // namespace

TEST_CASE("host_settings", "[ctest][host-settings][local-fast]")
{
    testRoundTrip();
    testOrderIsDeterministic();
    testClamping();
    testTruncation();
    testRejection();
    testMismatch();
    testLocalMods();
}

TEST_CASE("host_settings gameplay snapshot validates complete policy", "[ctest][host-settings][local-fast]")
{
    HostSettings selected             = sample();
    selected.ragingBarbarians         = true;
    selected.oneCityChallenge         = true;
    selected.resources                = 3;
    selected.aiResearchBonusPercent   = 37;
    selected.aiProductionBonusPercent = 161;
    selected.aiGoldBonusPercent       = 200;
    selected.aiFoodBonusPercent       = 99;
    selected.aiCultureBonusPercent    = 1;
    selected.dominationMinimumTurns   = 5;
    selected.combatSpeed              = 1;
    selected.turnLimit                = 3;
    selected.startingEra              = 2;
    selected.multiplayerAiDifficulty  = 4;
    selected.skipSpaceshipScenes      = true;
    selected.unitMovement             = 2;
    selected.technologyCostMultiplier = 100;
    selected.gotwCustomWeek           = true;
    selected.gotwWeek                 = 123456;
    selected.gotwSeed                 = 210;
    selected.gotwStandardRules        = false;
    selected.rulesDigestPresent       = true;
    selected.rulesDigest.fill(0xA5);
    const auto bytes   = Encode(selected);
    const auto decoded = Decode(bytes);
    REQUIRE(decoded);
    CHECK(decoded->aiCivilizations == 2);
    CHECK(decoded->ragingBarbarians);
    CHECK(decoded->oneCityChallenge);
    CHECK(decoded->resources == 3);
    CHECK(decoded->aiResearchBonusPercent == 37);
    CHECK(decoded->aiProductionBonusPercent == 161);
    CHECK(decoded->aiGoldBonusPercent == 200);
    CHECK(decoded->aiFoodBonusPercent == 99);
    CHECK(decoded->aiCultureBonusPercent == 1);
    auto incompatible = bytes;
    incompatible[0]   = 1;
    CHECK_FALSE(Decode(incompatible));
    for (uint8_t limit = 0; limit <= 4; ++limit)
    {
        selected.turnLimit = limit;
        const auto each    = Decode(Encode(selected));
        REQUIRE(each);
        CHECK(each->turnLimit == limit);
    }
    selected.turnLimit = 3;
    for (uint8_t era = 0; era <= 4; ++era)
    {
        selected.startingEra = era;
        const auto each      = Decode(Encode(selected));
        REQUIRE(each);
        CHECK(each->startingEra == era);
    }
    selected.startingEra = 2;
    for (uint8_t difficulty = 2; difficulty <= 4; ++difficulty)
    {
        selected.multiplayerAiDifficulty = difficulty;
        const auto each                  = Decode(Encode(selected));
        REQUIRE(each);
        CHECK(each->multiplayerAiDifficulty == difficulty);
    }
    for (const bool skip : { false, true })
    {
        selected.skipSpaceshipScenes = skip;
        const auto each              = Decode(Encode(selected));
        REQUIRE(each);
        CHECK(each->skipSpaceshipScenes == skip);
    }
    for (const int32_t movement : { 0, 1, 2 })
    {
        selected.unitMovement = movement;
        const auto each       = Decode(Encode(selected));
        REQUIRE(each);
        CHECK(each->unitMovement == movement);
    }
    selected.unitMovement            = 2;
    selected.skipSpaceshipScenes     = true;
    selected.multiplayerAiDifficulty = 4;
    const auto rejected              = ResolveForGame(true, { State::kReceived, incompatible, true }, selected);
    CHECK_FALSE(rejected.settings);
    CHECK(decoded->dominationMinimumTurns == 5);
    CHECK(decoded->combatSpeed == 1);
    CHECK(decoded->turnLimit == 3);
    CHECK(decoded->startingEra == 2);
    CHECK(decoded->multiplayerAiDifficulty == 4);
    CHECK(decoded->skipSpaceshipScenes);
    CHECK(decoded->unitMovement == 2);
    CHECK(decoded->technologyCostMultiplier == 100);
    CHECK(decoded->gotwCustomWeek);
    CHECK(decoded->gotwWeek == 123456);
    CHECK(decoded->gotwSeed == 210);
    CHECK(!decoded->gotwStandardRules);
    CHECK(decoded->rulesDigest == selected.rulesDigest);
    CHECK(Encode(*decoded) == bytes);

    for (const auto [offset, value] : std::vector<std::pair<size_t, uint8_t>>{
             { 1, 7 }, { 5, 2 }, { 6, 201 }, { 7, 201 }, { 8, 201 }, { 9, 201 }, { 10, 201 }, { 11, 2 }, { 12, 2 }, { 21, 5 }, { 22, 5 }, { 23, 1 }, { 23, 5 }, { 24, 2 }, { 25, 3 }, { 26, 0 }, { 26, 101 } })
    {
        auto invalid    = bytes;
        invalid[offset] = value;
        CHECK(!Decode(invalid));
    }
    // Peers must use a supported Domination value and no undefined flag bit.
    auto unsupported = bytes;
    unsupported[4]   = bytes[4] | 0x80;
    CHECK(!Decode(unsupported));
    unsupported     = bytes;
    unsupported[11] = 1;
    CHECK(!Decode(unsupported));
    auto invalid = bytes;
    invalid[17] ^= 1;
    CHECK(!Decode(invalid)); // Seed must be derived from the selected week.
    invalid = bytes;
    invalid[4] &= ~uint8_t{ 4 };
    CHECK(!Decode(invalid)); // Automatic week cannot carry a custom seed/week.
    for (size_t length = 0; length < bytes.size(); ++length)
    {
        CHECK(!Decode(std::span(bytes).first(length)));
    }
}

TEST_CASE("host_settings network game rejects stale and unverified settings", "[ctest][host-settings][local-fast]")
{
    HostSettings local       = sample();
    local.rulesDigestPresent = true;
    local.rulesDigest.fill(9);
    auto       status = statusWith(State::kReceived, Encode(local));
    const auto frozen = ResolveForGame(true, status, local);
    REQUIRE(frozen.settings);
    CHECK(frozen.state == SnapshotState::Received);
    local.resources = 3;
    CHECK(frozen.settings->resources == 0);
    CHECK(ResolveForGame(true, status, local).settings->resources == 0);
    auto truncated          = local;
    truncated.modsTruncated = true;
    CHECK(!ResolveForGame(true, status, truncated).settings);
    status.game_ready = false;
    CHECK(ResolveForGame(true, status, local).state == SnapshotState::Pending);
    status.game_ready = true;
    local.rulesDigest[0] ^= 1;
    CHECK(ResolveForGame(true, status, local).state == SnapshotState::Incompatible);
    local.rulesDigestPresent = false;
    CHECK(!ResolveForGame(true, status, local).settings);
    status.bytes = { 1, 4, 0, 0 };
    CHECK(ResolveForGame(true, status, local).state == SnapshotState::Incompatible);
    status = statusWith(State::kUnavailable, {});
    CHECK(ResolveForGame(true, status, local).state == SnapshotState::Missing);
    local.aiCivilizations   = 6;
    const auto singlePlayer = ResolveForGame(false, status, local);
    REQUIRE(singlePlayer.settings);
    CHECK(singlePlayer.state == SnapshotState::Local);
    CHECK(singlePlayer.settings->aiCivilizations == 6);
}

TEST_CASE("host_settings normalizes local selections before encoding", "[ctest][host-settings][local-fast]")
{
    HostSettings local;
    local.aiCivilizations          = 6;
    local.resources                = 2;
    local.aiResearchBonusPercent   = -1;
    local.aiProductionBonusPercent = 300;
    local.aiGoldBonusPercent       = 201;
    local.aiFoodBonusPercent       = -5;
    local.aiCultureBonusPercent    = 150;
    local.dominationMinimumTurns   = 1;
    local.combatSpeed              = -1;
    local.unitMovement             = 7;
    local.technologyCostMultiplier = 500;
    local.gotwCustomWeek           = true;
    local.gotwWeek                 = 1;
    local.gotwSeed                 = 99;
    const auto encoded             = Decode(Encode(local));
    REQUIRE(encoded);
    CHECK(encoded->aiCivilizations == 6);
    CHECK(encoded->resources == 0);
    CHECK(encoded->aiResearchBonusPercent == 0);
    CHECK(encoded->aiProductionBonusPercent == 200);
    CHECK(encoded->aiGoldBonusPercent == 200);
    CHECK(encoded->aiFoodBonusPercent == 0);
    CHECK(encoded->aiCultureBonusPercent == 150);
    CHECK(encoded->dominationMinimumTurns == 10);
    CHECK(encoded->combatSpeed == 0);
    CHECK(encoded->unitMovement == 2);
    CHECK(encoded->technologyCostMultiplier == 100);
    local.technologyCostMultiplier = 0;
    CHECK(Normalize(local).technologyCostMultiplier == 1);
    CHECK(encoded->gotwWeek == 1);
    CHECK(encoded->gotwSeed == 2);
    local.gotwWeek         = 0xFFFFFFFFu;
    const auto invalidWeek = Normalize(local);
    CHECK(!invalidWeek.gotwCustomWeek);
    CHECK(invalidWeek.gotwWeek == 0);
    CHECK(invalidWeek.gotwSeed == 0);
}

TEST_CASE("host_settings keeps the Game of the Week civilization local", "[ctest][host-settings][local-fast]")
{
    HostSettings local           = sample();
    local.gotwCustomCivilization = true;
    local.gotwCivilization       = 9;
    const auto network           = Normalize(local);
    CHECK(!network.gotwCustomCivilization);
    CHECK(network.gotwCivilization == 0);
    CHECK(!Normalize(local, true).gotwCustomCivilization);
    const auto kept = Normalize(local, false);
    CHECK(kept.gotwCustomCivilization);
    CHECK(kept.gotwCivilization == 9);
    const auto resolved = ResolveForGame(false, statusWith(State::kNone, {}), local);
    REQUIRE(resolved.settings);
    CHECK(resolved.settings->gotwCustomCivilization);
    CHECK(resolved.settings->gotwCivilization == 9);

    local.gotwCivilization = 16;
    const auto invalid     = Normalize(local, false);
    CHECK(!invalid.gotwCustomCivilization);
    CHECK(invalid.gotwCivilization == 0);
    local.gotwCivilization       = 9;
    local.gotwCustomCivilization = false;
    CHECK(Normalize(local, false).gotwCivilization == 0);

    // The wire format never carries the civilization.
    local.gotwCustomCivilization = true;
    CHECK(Encode(local) == Encode(sample()));
    const auto decoded = Decode(Encode(local));
    REQUIRE(decoded);
    CHECK(!decoded->gotwCustomCivilization);
    CHECK(decoded->gotwCivilization == 0);
}

TEST_CASE("host_settings lobby warning names the mods when the lists compare", "[ctest][host-settings]")
{
    HostSettings host       = sample();
    host.rulesDigestPresent = true;
    host.rulesDigest.fill(7);
    HostSettings local = host;
    auto         lobby = statusWith(State::kReceived, Encode(host));
    lobby.game_ready   = false;
    CHECK_FALSE(CheckLobbyContent(lobby, local));

    local.mods.pop_back();
    auto warning = CheckLobbyContent(lobby, local);
    REQUIRE(warning);
    CHECK(warning->title == "Mods differ from the host");
    CHECK(warning->message == "Keshik Movement: host on, you off. Match the host's mods to play this game.");

    local      = host;
    local.mods = { { "hills_production", "1.3.0", "Hills Production" }, { "keshik_movement", "0.4.1", "Keshik Movement" }, { "zebra", "1", "Zebra" } };
    warning    = CheckLobbyContent(lobby, local);
    REQUIRE(warning);
    CHECK(warning->title == "Mods differ from the host");
    CHECK(warning->message == "Hills Production: different version. Zebra: host off, you on. Match the host's mods to play this game.");
}

TEST_CASE("host_settings lobby warning says the content differs when it cannot name mods", "[ctest][host-settings]")
{
    HostSettings host       = sample();
    host.rulesDigestPresent = true;
    host.rulesDigest.fill(7);
    const auto generic = [](const std::optional<LobbyWarning>& warning)
    {
        REQUIRE(warning);
        CHECK(warning->title == "Mods or rules differ");
        CHECK(warning->message == "Your mods or rules must match the host's before the game can start.");
    };
    auto lobby       = statusWith(State::kReceived, Encode(host));
    lobby.game_ready = false;

    HostSettings otherDigest = host;
    otherDigest.rulesDigest[0] ^= 1;
    generic(CheckLobbyContent(lobby, otherDigest));

    HostSettings unverified       = host;
    unverified.rulesDigestPresent = false;
    generic(CheckLobbyContent(lobby, unverified));

    HostSettings localTruncated  = host;
    localTruncated.modsTruncated = true;
    generic(CheckLobbyContent(lobby, localTruncated));

    HostSettings hostTruncated  = host;
    hostTruncated.modsTruncated = true;
    auto truncatedLobby         = statusWith(State::kReceived, Encode(hostTruncated));
    truncatedLobby.game_ready   = false;
    generic(CheckLobbyContent(truncatedLobby, host));

    auto old       = statusWith(State::kReceived, { 1, 4, 0, 0 });
    old.game_ready = false;
    generic(CheckLobbyContent(old, host));
}

TEST_CASE("host_settings lobby warning waits for lobby bytes and runs the admission comparison", "[ctest][host-settings]")
{
    HostSettings host       = sample();
    host.rulesDigestPresent = true;
    host.rulesDigest.fill(7);
    HostSettings differing = host;
    differing.mods.pop_back();

    for (const State state : { State::kNone, State::kHost, State::kPending, State::kUnavailable })
    {
        auto status       = statusWith(state, Encode(host));
        status.game_ready = false;
        CHECK_FALSE(CheckLobbyContent(status, differing));
    }
    auto ready = statusWith(State::kReceived, Encode(host));
    CHECK(ready.game_ready);
    CHECK_FALSE(CheckLobbyContent(ready, differing));

    const HostSettings locals[] = { host, differing, [&]
                                    {
                                        auto digest = host;
                                        digest.rulesDigest[3] ^= 1;
                                        return digest;
                                    }(),
                                    [&]
                                    {
                                        auto none = host;
                                        none.mods.clear();
                                        none.rulesDigestPresent = false;
                                        return none;
                                    }() };
    for (const auto& local : locals)
    {
        auto status       = statusWith(State::kReceived, Encode(host));
        status.game_ready = false;
        const bool warns  = CheckLobbyContent(status, local).has_value();
        status.game_ready = true;
        CHECK(warns == (ResolveForGame(true, status, local).state == SnapshotState::Incompatible));
    }
}

TEST_CASE("host_settings match plan lists the host's mods in load order or says why not", "[ctest][host-settings]")
{
    HostSettings host                         = sample();
    host.rulesDigestPresent                   = true;
    host.mods[0].order                        = 1;
    host.mods[1].order                        = 0;
    const std::vector<InstalledMod> installed = { { "hills_production", "1.2.0", "Hills Production", true, true },
                                                  { "keshik_movement", "0.4.1", "Keshik Movement", true, true },
                                                  { "unused", "1", "Unused", true, true } };

    auto plan = PlanHostMatch(host, installed, false);
    CHECK(plan.problem.empty());
    CHECK(plan.ids == std::vector<std::string>{ "keshik_movement", "hills_production" });

    HostSettings bare;
    bare.rulesDigestPresent = true;
    plan                    = PlanHostMatch(bare, installed, false);
    CHECK((plan.problem.empty() && plan.ids.empty()));
    // Nothing applied here could be confirmed against a host that sent no digest.
    CHECK(PlanHostMatch(HostSettings{}, installed, false).problem == "The host's mods can't be matched automatically");

    auto shadowed = installed;
    shadowed.insert(shadowed.begin(), { "keshik_movement", "0.4.1", "Keshik Movement", true, false });
    CHECK(PlanHostMatch(host, shadowed, false).problem.empty());

    auto other         = installed;
    other[0].version   = "1.3.0";
    other[1].matchable = false;
    other.push_back({ "broken", "2", "Broken", true, false });
    host.mods.push_back({ "absent", "1", "Absent Mod", 2 });
    host.mods.push_back({ "broken", "2", "", 3 });
    plan = PlanHostMatch(host, other, false);
    CHECK(plan.ids.empty());
    CHECK(plan.problem == "Keshik Movement: needs a restart to turn on. Hills Production: host has version 1.2.0, you have 1.3.0. "
                          "Absent Mod: not installed. broken: your copy can't be used");

    host.mods.push_back({ "fifth", "1", "Fifth", 4 });
    CHECK(PlanHostMatch(host, other, false).problem.ends_with("broken: your copy can't be used. 1 more mods can't be matched"));

    host = sample();
    CHECK(PlanHostMatch(host, installed, false).problem == "The host's mods can't be matched automatically");
    host.rulesDigestPresent = true;
    CHECK(PlanHostMatch(host, installed, true).problem == "One of your mods needs a restart to turn off");
    host.modsTruncated = true;
    CHECK(PlanHostMatch(host, installed, false).problem == "The host's full mod list could not be checked");
}

TEST_CASE("host_settings accepts content without a script in the loadout digest", "[ctest][host-settings]")
{
    using rex::system::ModPayloadKind;
    CHECK_FALSE(CanMatchPayload(ModPayloadKind::kNative));
    CHECK(CanMatchPayload(ModPayloadKind::kLua));
    auto local               = sample();
    local.rulesDigestPresent = CanMatchPayload(ModPayloadKind::kNone);
    REQUIRE(local.rulesDigestPresent);
    local.civilizationDigest.fill(7);
    const auto decoded = Decode(Encode(local));
    REQUIRE(decoded);
    CHECK(CompareContent(*decoded, local) == ContentMismatch::None);
}

TEST_CASE("host_settings carries the custom civilization fingerprint only when it is not empty", "[ctest][host-settings]")
{
    HostSettings local       = sample();
    local.rulesDigestPresent = true;
    local.rulesDigest.fill(9);
    const auto empty = Encode(local);
    CHECK((empty[4] & 0x40) == 0);

    local.civilizationDigest.fill(5);
    const auto bytes = Encode(local);
    CHECK((bytes[4] & 0x40) == 0x40);
    CHECK(bytes.size() == empty.size() + local.civilizationDigest.size());
    const auto decoded = Decode(bytes);
    REQUIRE(decoded);
    CHECK(decoded->civilizationDigest == local.civilizationDigest);
    CHECK(decoded->rulesDigest == local.rulesDigest);
    CHECK(sameMods(decoded->mods, local.mods));
    CHECK(Encode(*decoded) == bytes);

    const auto older = Decode(empty);
    REQUIRE(older);
    CHECK(older->civilizationDigest == std::array<uint8_t, 32>{});

    auto zero = bytes;
    std::fill_n(zero.begin() + 27 + 32, 32, uint8_t{ 0 });
    CHECK_FALSE(Decode(zero));
    for (size_t length = 0; length < bytes.size(); ++length)
    {
        CHECK_FALSE(Decode(std::span(bytes).first(length)));
    }
    local.rulesDigestPresent = false;
    local.rulesDigest.fill(0);
    local.mods.clear();
    const auto alone = Decode(Encode(local));
    REQUIRE(alone);
    CHECK(alone->civilizationDigest == local.civilizationDigest);
    CHECK_FALSE(alone->rulesDigestPresent);
}

TEST_CASE("host_settings compares custom civilizations after mods and rules", "[ctest][host-settings]")
{
    HostSettings host       = sample();
    host.rulesDigestPresent = true;
    host.rulesDigest.fill(7);
    HostSettings local = host;
    CHECK(CompareContent(host, local) == ContentMismatch::None);

    host.civilizationDigest.fill(3);
    CHECK(CompareContent(host, local) == ContentMismatch::Civilizations);
    CHECK(CompareContent(local, host) == ContentMismatch::Civilizations);
    local.civilizationDigest = host.civilizationDigest;
    CHECK(CompareContent(host, local) == ContentMismatch::None);
    local.civilizationDigest[31] ^= 1;
    CHECK(CompareContent(host, local) == ContentMismatch::Civilizations);

    auto mods = local;
    mods.mods.pop_back();
    CHECK(CompareContent(host, mods) == ContentMismatch::Mods);
    auto rules = local;
    rules.rulesDigest[0] ^= 1;
    CHECK(CompareContent(host, rules) == ContentMismatch::Rules);

    HostSettings none;
    CHECK(CompareContent(none, none) == ContentMismatch::None);
}

TEST_CASE("host_settings refuses a game whose custom civilizations differ", "[ctest][host-settings]")
{
    HostSettings host       = sample();
    host.rulesDigestPresent = true;
    host.rulesDigest.fill(7);
    host.civilizationDigest.fill(3);
    HostSettings local = host;
    auto         lobby = statusWith(State::kReceived, Encode(host));
    CHECK(ResolveForGame(true, lobby, local).state == SnapshotState::Received);
    CHECK_FALSE(CheckLobbyContent({ State::kReceived, Encode(host), false }, local));

    for (const auto& other : { std::array<uint8_t, 32>{}, std::array<uint8_t, 32>{ 4 } })
    {
        local.civilizationDigest = other;
        const auto resolved      = ResolveForGame(true, lobby, local);
        CHECK(resolved.state == SnapshotState::Incompatible);
        CHECK_FALSE(resolved.settings);
        CHECK(resolved.diagnostic == "The host's custom civilizations differ from yours");
        const auto warning = CheckLobbyContent({ State::kReceived, Encode(host), false }, local);
        REQUIRE(warning);
        CHECK(warning->title == "Custom civilizations differ from the host's");
        CHECK(warning->message == "Your custom civilization packages, their versions and their order must match the host's before the game can start.");
    }

    HostSettings older       = sample();
    older.rulesDigestPresent = true;
    older.rulesDigest.fill(7);
    local = older;
    local.civilizationDigest.fill(3);
    CHECK(CheckLobbyContent({ State::kReceived, Encode(older), false }, local));
    CHECK(ResolveForGame(true, statusWith(State::kReceived, Encode(older)), local).state == SnapshotState::Incompatible);
    CHECK_FALSE(CheckLobbyContent({ State::kReceived, Encode(older), false }, older));
}

TEST_CASE("host_settings checks the civilizations alone for a caller without the local settings", "[ctest][host-settings]")
{
    HostSettings host;
    host.civilizationDigest.fill(3);
    const std::array<uint8_t, 32> same = host.civilizationDigest;
    const std::array<uint8_t, 32> none{};

    CHECK_FALSE(CheckLobbyCivilizations({ State::kReceived, Encode(host), false }, same));
    const auto differs = CheckLobbyCivilizations({ State::kReceived, Encode(host), false }, none);
    REQUIRE(differs);
    CHECK(differs->title == "Custom civilizations differ from the host's");
    CHECK(CheckLobbyCivilizations({ State::kReceived, Encode(HostSettings{}), false }, same));
    CHECK_FALSE(CheckLobbyCivilizations({ State::kReceived, Encode(HostSettings{}), false }, none));

    CHECK_FALSE(CheckLobbyCivilizations({ State::kReceived, Encode(host), true }, none));
    for (const State state : { State::kNone, State::kHost, State::kPending, State::kUnavailable })
    {
        CHECK_FALSE(CheckLobbyCivilizations({ state, Encode(host), false }, none));
    }

    CHECK(CheckLobbyCivilizations({ State::kReceived, { 1, 4, 0, 0 }, false }, same));
    CHECK_FALSE(CheckLobbyCivilizations({ State::kReceived, { 1, 4, 0, 0 }, false }, none));
    auto advertised = Encode(host);
    REQUIRE((advertised[4] & 0x40) == 0x40);
    advertised[1] = 0xFF; // Invalid AI count: the bytes no longer decode.
    REQUIRE_FALSE(Decode(advertised));
    CHECK(CheckLobbyCivilizations({ State::kReceived, advertised, false }, none));
    CHECK(CheckLobbyCivilizations({ State::kReceived, advertised, false }, same));
    advertised[4] &= ~uint8_t{ 0x40 };
    CHECK_FALSE(CheckLobbyCivilizations({ State::kReceived, advertised, false }, none));
}

TEST_CASE("host_settings tells a peer with civilizations to wait for the host's snapshot, then admission decides", "[ctest][host-settings]")
{
    HostSettings host;
    host.civilizationDigest.fill(3);
    HostSettings local;
    local.civilizationDigest.fill(4);

    for (const State state : { State::kPending, State::kUnavailable })
    {
        Status pending;
        pending.state      = state;
        const auto waiting = CheckLobbyContent(pending, local);
        REQUIRE(waiting);
        CHECK(waiting->title == "Waiting for the host's content");
        CHECK(CheckLobbyCivilizations(pending, local.civilizationDigest));
        CHECK_FALSE(CheckLobbyContent(pending, {}));
        CHECK_FALSE(CheckLobbyCivilizations(pending, {}));
    }

    const auto admitted = ResolveForGame(true, statusWith(State::kReceived, Encode(host)), local);
    CHECK(admitted.state == SnapshotState::Incompatible);
    CHECK_FALSE(admitted.settings);
}
