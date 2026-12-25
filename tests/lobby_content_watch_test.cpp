#include "lobby_content_watch.h"

#include "custom_civilization_definition.h"
#include "gameplay_session_settings.h"

#include <catch2/catch_test_macros.hpp>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

namespace host = rerevved::host_settings;
using rex::session_data::State;
using rex::session_data::Status;

int                      localReads = 0;
std::vector<std::string> posted;

host::HostSettings withMods(std::vector<host::ModRef> mods)
{
    host::HostSettings settings;
    settings.mods = std::move(mods);
    return settings;
}

host::HostSettings hostSettings;
host::HostSettings localSettings;

host::HostSettings readLocal()
{
    ++localReads;
    return localSettings;
}

void post(const host::LobbyWarning& warning)
{
    posted.push_back(warning.title + "|" + warning.message);
}

Status lobby(const host::HostSettings& settings, State state = State::kReceived, bool ready = false)
{
    return { state, host::Encode(settings), ready };
}

} // namespace

TEST_CASE("ready_press_is_refused_only_when_admission_would_refuse", "[ctest][native-settings]")
{
    namespace watch = rerevved::lobby_content_watch;
    hostSettings    = withMods({ { "founding-militia", "1.0", "Founding Militia" } });
    localSettings   = {};

    const auto refusal = watch::ReadyRefusal(lobby(hostSettings), readLocal);
    REQUIRE(refusal);
    CHECK(refusal->title == "Mods differ from the host");

    CHECK_FALSE(watch::ReadyRefusal(lobby(localSettings), readLocal));
    CHECK_FALSE(watch::ReadyRefusal(lobby(hostSettings, State::kHost), readLocal));
    CHECK_FALSE(watch::ReadyRefusal({ State::kPending, {}, false }, readLocal));
    CHECK_FALSE(watch::ReadyRefusal({ State::kNone, {}, false }, readLocal));
}

TEST_CASE("lobby content watch warns once for each set of host bytes", "[ctest][lobby-content-watch]")
{
    localReads = 0;
    posted.clear();
    hostSettings  = withMods({ { "hills_production", "1.2.0", "Hills Production" } });
    localSettings = withMods({});
    rerevved::lobby_content_watch::Watch watch;

    const auto status = lobby(hostSettings);
    watch.Poll(status, readLocal, post);
    watch.Poll(status, readLocal, post);
    watch.Poll(status, readLocal, post);
    REQUIRE(posted.size() == 1);
    CHECK(posted[0] == "Mods differ from the host|Hills Production: host on, you off. Match the host's mods to play this game.");
    CHECK(localReads == 1);

    auto changed = hostSettings;
    changed.mods.push_back({ "keshik_movement", "0.4.1", "Keshik Movement" });
    watch.Poll(lobby(changed), readLocal, post);
    CHECK(posted.size() == 2);
    watch.Poll({}, readLocal, post);
    watch.Poll(lobby(changed), readLocal, post);
    CHECK(posted.size() == 3);
}

TEST_CASE("lobby content watch stays quiet for matching content and game-ready bytes", "[ctest][lobby-content-watch]")
{
    localReads = 0;
    posted.clear();
    hostSettings                    = withMods({ { "hills_production", "1.2.0", "Hills Production" } });
    hostSettings.rulesDigestPresent = true;
    hostSettings.rulesDigest.fill(7);
    localSettings = hostSettings;
    rerevved::lobby_content_watch::Watch watch;

    watch.Poll(lobby(hostSettings), readLocal, post);
    CHECK(posted.empty());
    CHECK(localReads == 1);

    localSettings = withMods({});
    watch.Poll(lobby(withMods({ { "other", "1", "Other" } })), readLocal, post);
    REQUIRE(posted.size() == 1);

    rerevved::lobby_content_watch::Watch other;
    other.Poll(lobby(hostSettings, State::kReceived, true), readLocal, post);
    other.Poll(lobby(hostSettings, State::kHost), readLocal, post);
    other.Poll(lobby(hostSettings, State::kPending), readLocal, post);
    CHECK(posted.size() == 1);
}

TEST_CASE("lobby content watch skips a poll while another thread holds the rule boundary", "[ctest][lobby-content-watch]")
{
    localReads = 0;
    posted.clear();
    hostSettings  = withMods({ { "hills_production", "1.2.0", "Hills Production" } });
    localSettings = withMods({});
    rerevved::lobby_content_watch::Watch watch;
    const auto                           status = lobby(hostSettings);

    std::mutex              gate;
    std::condition_variable changed;
    bool                    held     = false;
    bool                    released = false;
    std::thread             holder(
        [&]
        {
            const auto       boundary = rerevved::gameplay_session::LockRuleBoundary();
            std::unique_lock lock(gate);
            held = true;
            changed.notify_all();
            changed.wait(lock, [&]
                         {
                             return released;
                         });
        });
    {
        std::unique_lock lock(gate);
        changed.wait(lock, [&]
                     {
                         return held;
                     });
    }
    watch.Poll(status, readLocal, post);
    CHECK(posted.empty());
    CHECK(localReads == 0);
    {
        std::lock_guard lock(gate);
        released = true;
    }
    changed.notify_all();
    holder.join();

    watch.Poll(status, readLocal, post);
    CHECK(posted.size() == 1);
    CHECK(localReads == 1);
}

namespace
{

// Another thread holds the rule boundary for this object's lifetime, as a stuck setup does.
class RuleBoundaryHolder
{
public:
    RuleBoundaryHolder()
    : holder_(
          [this]
          {
              const auto       boundary = rerevved::gameplay_session::LockRuleBoundary();
              std::unique_lock lock(gate_);
              held_ = true;
              changed_.notify_all();
              changed_.wait(lock, [this]
                            {
                                return released_;
                            });
          })
    {
        std::unique_lock lock(gate_);
        changed_.wait(lock, [this]
                      {
                          return held_;
                      });
    }

    ~RuleBoundaryHolder()
    {
        {
            std::lock_guard lock(gate_);
            released_ = true;
        }
        changed_.notify_all();
        holder_.join();
    }

    RuleBoundaryHolder(const RuleBoundaryHolder&)            = delete;
    RuleBoundaryHolder& operator=(const RuleBoundaryHolder&) = delete;

private:
    std::mutex              gate_;
    std::condition_variable changed_;
    bool                    held_     = false;
    bool                    released_ = false;
    std::thread             holder_;
};

std::vector<rerevved::custom_civilization::Loaded> oneCivilization(std::string version)
{
    rerevved::custom_civilization::Loaded entry;
    entry.packageId               = "package";
    entry.packageVersion          = std::move(version);
    entry.definition.civilization = "People";
    entry.definition.leader       = "Leader";
    std::vector<rerevved::custom_civilization::Loaded> loaded;
    loaded.push_back(std::move(entry));
    return loaded;
}

} // namespace

TEST_CASE("ready press is refused when the custom civilizations differ from the host's", "[ctest][lobby-content-watch]")
{
    namespace watch      = rerevved::lobby_content_watch;
    namespace definition = rerevved::custom_civilization;
    const auto mine      = definition::MappingFingerprint(oneCivilization("1.0.0"));
    const auto theirs    = definition::MappingFingerprint(oneCivilization("1.0.1"));

    localSettings                    = {};
    hostSettings                     = {};
    hostSettings.civilizationDigest  = theirs;
    localSettings.civilizationDigest = mine;
    const auto refusal               = watch::ReadyRefusal(lobby(hostSettings), readLocal);
    REQUIRE(refusal);
    CHECK(refusal->title == "Custom civilizations differ from the host's");

    CHECK_FALSE(watch::ReadyRefusal(lobby(hostSettings, State::kHost), readLocal));
    localSettings.civilizationDigest = theirs;
    CHECK_FALSE(watch::ReadyRefusal(lobby(hostSettings), readLocal));
    hostSettings.civilizationDigest = {};
    CHECK(watch::ReadyRefusal(lobby(hostSettings), readLocal));
}

TEST_CASE("ready press fails closed on civilizations when the rule boundary is held", "[ctest][lobby-content-watch]")
{
    namespace watch      = rerevved::lobby_content_watch;
    namespace definition = rerevved::custom_civilization;
    localReads           = 0;
    hostSettings         = {};
    localSettings        = {};

    definition::SetLoaded({});
    {
        const RuleBoundaryHolder held;
        CHECK_FALSE(watch::ReadyRefusal(lobby(hostSettings), readLocal));
    }

    definition::SetLoaded(oneCivilization("1.0.0"));
    hostSettings.civilizationDigest = definition::MappingFingerprint(oneCivilization("1.0.1"));
    {
        const RuleBoundaryHolder held;
        const auto               refusal = watch::ReadyRefusal(lobby(hostSettings), readLocal);
        REQUIRE(refusal);
        CHECK(refusal->title == "Custom civilizations differ from the host's");
        CHECK(watch::ReadyRefusal({ State::kReceived, { 1, 4, 0, 0 }, false }, readLocal));
        CHECK_FALSE(watch::ReadyRefusal(lobby(hostSettings, State::kHost), readLocal));
        hostSettings.civilizationDigest = definition::LoadedFingerprint();
        CHECK_FALSE(watch::ReadyRefusal(lobby(hostSettings), readLocal));
    }
    CHECK(localReads == 0);
    definition::SetLoaded({});
}

namespace
{

int announcements = 0;

void throwingPoster(const host::LobbyWarning&)
{
    ++announcements;
    throw std::runtime_error("notification failed");
}

host::HostSettings throwingLocal()
{
    throw std::runtime_error("settings failed");
}

} // namespace

TEST_CASE("ready press stays refused when the announcement or the comparison throws", "[ctest][lobby-content-watch]")
{
    namespace watch      = rerevved::lobby_content_watch;
    namespace definition = rerevved::custom_civilization;
    definition::SetLoaded({});
    announcements                   = 0;
    hostSettings                    = {};
    localSettings                   = {};
    hostSettings.civilizationDigest = definition::MappingFingerprint(oneCivilization("1.0.0"));

    CHECK(watch::RefuseReady(lobby(hostSettings), readLocal, throwingPoster));
    CHECK(announcements == 1);
    {
        const RuleBoundaryHolder held;
        CHECK(watch::RefuseReady(lobby(hostSettings), readLocal, throwingPoster));
    }
    CHECK(announcements == 2);

    CHECK(watch::RefuseReady(lobby(hostSettings), throwingLocal, post));
    CHECK_FALSE(watch::RefuseReady(lobby(host::HostSettings{}), throwingLocal, post));
    definition::SetLoaded(oneCivilization("1.0.0"));
    CHECK(watch::RefuseReady(lobby(host::HostSettings{}), throwingLocal, post));
    CHECK_FALSE(watch::RefuseReady(lobby(hostSettings, State::kHost), throwingLocal, post));
    definition::SetLoaded({});

    announcements = 0;
    CHECK_FALSE(watch::RefuseReady(lobby(host::HostSettings{}), readLocal, throwingPoster));
    CHECK(announcements == 0);
}

TEST_CASE("ready press waits for the host's snapshot only with custom civilizations loaded", "[ctest][lobby-content-watch]")
{
    namespace watch      = rerevved::lobby_content_watch;
    namespace definition = rerevved::custom_civilization;
    hostSettings         = {};
    localSettings        = {};
    posted.clear();

    for (const State state : { State::kPending, State::kUnavailable })
    {
        localSettings = {};
        CHECK_FALSE(watch::ReadyRefusal({ state, {}, false }, readLocal));
        definition::SetLoaded(oneCivilization("1.0.0"));
        localSettings.civilizationDigest = definition::LoadedFingerprint();
        const auto refusal               = watch::ReadyRefusal({ state, {}, false }, readLocal);
        REQUIRE(refusal);
        CHECK(refusal->title == "Waiting for the host's content");
        {
            const RuleBoundaryHolder held;
            CHECK(watch::ReadyRefusal({ state, {}, false }, readLocal));
        }
        CHECK(watch::RefuseReady({ state, {}, false }, readLocal, post));
        definition::SetLoaded({});
    }
    definition::SetLoaded(oneCivilization("1.0.0"));
    localSettings.civilizationDigest = definition::LoadedFingerprint();
    CHECK_FALSE(watch::ReadyRefusal({ State::kHost, {}, false }, readLocal));
    CHECK_FALSE(watch::ReadyRefusal({ State::kNone, {}, false }, readLocal));
    definition::SetLoaded({});
}
