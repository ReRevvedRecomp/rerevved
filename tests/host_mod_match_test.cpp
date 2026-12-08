#include "host_mod_match.h"

#include <catch2/catch_test_macros.hpp>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{

namespace host  = rerevved::host_settings;
namespace match = rerevved::host_mod_match;
using rex::session_data::State;

const host::LobbyWarning kFallback{ "Mods differ from the host", "Match the host's mods to play this game." };

// The digest stands in for the content checksum: it follows the load order.
host::HostSettings settingsFor(const std::vector<std::string>& mods, uint8_t contentSalt)
{
    host::HostSettings settings;
    settings.rulesDigestPresent = true;
    for (size_t index = 0; index < mods.size(); ++index)
    {
        settings.mods.push_back({ mods[index], "1", mods[index], static_cast<uint32_t>(index) });
        settings.rulesDigest[index] = static_cast<uint8_t>(mods[index][0] + contentSalt);
    }
    return settings;
}

class FakeGame final : public match::Host
{
public:
    // The applied flag is process-wide; a case that stops early must not leave it set.
    ~FakeGame() override
    {
        session  = {};
        allowed  = true;
        frontend = true;
        restoreError.clear();
        restoreThrows = false;
        match::Restore(*this);
    }

    rex::session_data::Status Session() override
    {
        return session;
    }

    host::HostSettings Local() override
    {
        return settingsFor(applied, contentSalt);
    }

    std::vector<host::InstalledMod> Installed() override
    {
        return installed;
    }

    bool NativeActive() override
    {
        return false;
    }

    bool ReplacementAllowed() override
    {
        return allowed;
    }

    bool InFrontend() override
    {
        return frontend;
    }

    std::string ApplyForSession(const std::vector<std::string>& ids) override
    {
        ++applies;
        if (!applyError.empty())
        {
            return applyError;
        }
        applied = ids;
        return {};
    }

    std::string RestoreSaved() override
    {
        ++restores;
        if (restoreThrows)
        {
            throw std::runtime_error("restore");
        }
        if (!restoreError.empty())
        {
            return restoreError;
        }
        applied = saved;
        return {};
    }

    void Notify(const std::string& title, const std::string& message) override
    {
        notes.push_back(title + "|" + message);
    }

    void Join(const std::vector<std::string>& hostMods)
    {
        session = { State::kReceived, host::Encode(settingsFor(hostMods, 0)), false };
    }

    rex::session_data::Status       session;
    std::vector<host::InstalledMod> installed = { { "alpha", "1", "Alpha", true, true }, { "beta", "1", "Beta", true, true }, { "gamma", "1", "Gamma", true, true } };
    std::vector<std::string>        saved     = { "gamma" };
    std::vector<std::string>        applied   = { "gamma" };
    std::vector<std::string>        notes;
    std::string                     applyError;
    std::string                     restoreError;
    uint8_t                         contentSalt   = 0;
    bool                            allowed       = true;
    bool                            frontend      = true;
    bool                            restoreThrows = false;
    int                             applies       = 0;
    int                             restores      = 0;
};

} // namespace

TEST_CASE("host mod match takes the host's loadout for the session and returns the saved one", "[ctest][host-mod-match]")
{
    FakeGame game;
    game.Join({ "beta", "alpha" });

    match::Match(game, kFallback, false);
    CHECK(game.applied == std::vector<std::string>{ "beta", "alpha" });
    CHECK(game.saved == std::vector<std::string>{ "gamma" });
    CHECK(match::Active());
    REQUIRE(game.notes.size() == 1);
    CHECK(game.notes[0] == "Mods matched to the host|The host's 2 mods are on for this game. Your own mods return when you leave.");

    match::Match(game, kFallback, false);
    CHECK((game.applies == 1 && game.notes.size() == 1));

    match::Restore(game);
    game.session = { State::kHost, {}, false };
    game.allowed = false;
    match::Restore(game);
    CHECK((game.restores == 0 && match::Active()));

    // The session can be briefly absent while the game is still being played.
    game.session  = {};
    game.allowed  = true;
    game.frontend = false;
    match::Restore(game);
    CHECK((game.restores == 0 && match::Active()));

    game.frontend = true;
    match::Restore(game);
    CHECK(game.applied == std::vector<std::string>{ "gamma" });
    CHECK_FALSE(match::Active());
    match::Restore(game);
    CHECK(game.restores == 1);
}

TEST_CASE("host mod match turns mods off for a host without any", "[ctest][host-mod-match]")
{
    FakeGame game;
    game.Join({});

    match::Match(game, kFallback, false);
    CHECK(game.applied.empty());
    REQUIRE(game.notes.size() == 1);
    CHECK(game.notes[0] == "Mods matched to the host|Your mods are off for this game. They return when you leave.");

    game.session = {};
    match::Restore(game);
    CHECK_FALSE(match::Active());
}

TEST_CASE("host mod match leaves the loadout alone when it cannot match", "[ctest][host-mod-match]")
{
    FakeGame game;
    game.Join({ "alpha", "delta" });

    match::Match(game, kFallback, false);
    CHECK((game.applies == 0 && !match::Active()));
    REQUIRE(game.notes.size() == 1);
    CHECK(game.notes[0] == "Can't match the host's mods|delta: not installed.");

    match::Match(game, kFallback, true);
    CHECK(game.notes.size() == 1);

    game.Join({ "alpha" });
    game.allowed = false;
    match::Match(game, kFallback, false);
    game.allowed    = true;
    game.applyError = "refused";
    match::Match(game, kFallback, false);
    CHECK((game.applies == 1 && !match::Active() && game.applied == std::vector<std::string>{ "gamma" }));
    REQUIRE(game.notes.size() == 3);
    CHECK(game.notes[1] == "Mods differ from the host|Match the host's mods to play this game.");
    CHECK(game.notes[2] == "Can't match the host's mods|refused.");

    // Game-ready bytes belong to admission, not the lobby.
    game.applyError.clear();
    game.session.game_ready = true;
    match::Match(game, kFallback, false);
    CHECK((game.applies == 1 && game.notes.size() == 3));
}

TEST_CASE("host mod match backs out when the same mods hold different content", "[ctest][host-mod-match]")
{
    FakeGame game;
    game.Join({ "alpha" });
    game.contentSalt = 1;

    match::Match(game, kFallback, false);
    CHECK(game.applied == std::vector<std::string>{ "gamma" });
    CHECK_FALSE(match::Active());
    REQUIRE(game.notes.size() == 1);
    CHECK(game.notes[0] == "Can't match the host's mods|Your copy of a mod differs from the host's. Reinstall the host's mods to play this game.");
}

TEST_CASE("host mod match reports a back-out that fails and keeps the loadout marked", "[ctest][host-mod-match]")
{
    FakeGame game;
    game.Join({ "alpha" });
    game.contentSalt   = 1;
    game.restoreThrows = true;

    // Quiet does not hide it: the player's own mods are off.
    match::Match(game, kFallback, true);
    CHECK(game.applied == std::vector<std::string>{ "alpha" });
    CHECK(match::Active());
    REQUIRE(game.notes.size() == 1);
    CHECK(game.notes[0] == "Can't match the host's mods|Your copy of a mod differs from the host's, and your own mods did not come back on. Restart the game.");
}

TEST_CASE("host mod match is pending from the request until the queued job ends", "[ctest][host-mod-match]")
{
    std::function<void()> job;
    match::SetAppHooks({ .post = [&](std::function<void()> queued)
                         {
                             job = std::move(queued);
                             return true;
                         },
                         .inFrontend = []
                         {
                             return true;
                         } });
    CHECK_FALSE(match::MatchPending());
    CHECK(match::RequestMatch(kFallback, true));
    CHECK(match::MatchPending());
    REQUIRE(job);
    job();
    CHECK_FALSE(match::MatchPending());

    match::SetAppHooks({ .post = [](std::function<void()>)
                         {
                             return false;
                         },
                         .inFrontend = {} });
    CHECK_FALSE(match::RequestMatch(kFallback, true));
    CHECK_FALSE(match::MatchPending());
    match::SetAppHooks({});
}

TEST_CASE("host mod match gives up on a saved loadout the game refuses", "[ctest][host-mod-match]")
{
    FakeGame game;
    game.Join({ "alpha" });
    match::Match(game, kFallback, false);
    REQUIRE(match::Active());

    game.session      = {};
    game.restoreError = "refused";
    match::Restore(game);
    match::Restore(game);
    CHECK((game.restores == 1 && !match::Active()));
    CHECK(game.notes.back() == "Your mods were not restored|Restart the game to get your own mods back.");
}
