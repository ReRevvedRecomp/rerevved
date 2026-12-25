#include "lobby_content_watch.h"

#include "custom_civilization_definition.h"
#include "gameplay_session_settings.h"
#include "host_mod_match.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <rex/logging.h>
#include <rex/ui/notifications.h>

namespace rerevved::lobby_content_watch
{

namespace
{

constexpr std::chrono::milliseconds kPollInterval{ 500 };

std::atomic<bool>       running{ false };
std::mutex              wakeMutex;
std::condition_variable wake;
std::thread             thread;

void postWarning(const host_settings::LobbyWarning& warning)
{
    REXLOG_WARN("Lobby content: {}", warning.title);
    if (!host_mod_match::RequestMatch(warning, false))
    {
        rex::ui::PostNotification(warning.title, warning.message);
    }
}

host_settings::HostSettings localSettings()
{
    return host_settings::LocalSettings();
}

void run()
{
    Watch watch;
    while (running.load(std::memory_order_acquire))
    {
        try
        {
            const auto status = rex::session_data::Current();
            watch.Poll(status, localSettings, postWarning);
            if (host_mod_match::Active() && status.state == rex::session_data::State::kNone && gameplay_session::RuleReplacementAllowed())
            {
                host_mod_match::RequestRestore();
            }
        }
        catch (...)
        {
            REXLOG_ERROR("Lobby content: the comparison failed");
        }
        std::unique_lock lock(wakeMutex);
        wake.wait_for(lock, kPollInterval, []
                      {
                          return !running.load(std::memory_order_acquire);
                      });
    }
}

} // namespace

void Watch::Poll(const rex::session_data::Status& status, LocalProvider local, Poster post)
{
    if (status.state != rex::session_data::State::kReceived)
    {
        seen_.reset();
        return;
    }
    if (status.game_ready || (seen_ && *seen_ == status.bytes))
    {
        return;
    }
    // A stuck setup can hold the rule boundary; skipping leaves seen_ unset so a later poll retries.
    std::optional<host_settings::LobbyWarning> warning;
    {
        const auto boundary = gameplay_session::TryLockRuleBoundary();
        if (!boundary.owns_lock())
        {
            return;
        }
        seen_   = status.bytes;
        warning = host_settings::CheckLobbyContent(status, local());
    }
    if (warning)
    {
        post(*warning);
    }
}

std::optional<host_settings::LobbyWarning> ReadyRefusal(const rex::session_data::Status& status, LocalProvider local)
{
    const auto boundary = gameplay_session::TryLockRuleBoundary();
    if (!boundary.owns_lock())
    {
        // The fingerprint is read without the boundary.
        return host_settings::CheckLobbyCivilizations(status, custom_civilization::LoadedFingerprint());
    }
    return host_settings::CheckLobbyContent(status, local());
}

void Start()
{
    if (running.exchange(true, std::memory_order_acq_rel))
    {
        return;
    }
    thread = std::thread(run);
}

void Stop()
{
    if (!running.exchange(false, std::memory_order_acq_rel))
    {
        return;
    }
    {
        // Taking the lock orders the flag change before the waiter's next check.
        std::lock_guard lock(wakeMutex);
    }
    wake.notify_all();
    if (thread.joinable())
    {
        thread.join();
    }
}

} // namespace rerevved::lobby_content_watch

namespace rerevved::lobby_content_watch
{

bool RefuseReady(const rex::session_data::Status& status, LocalProvider local, Poster post)
{
    // A running match holds the rule boundary, which ReadyRefusal reads as nothing to refuse.
    if (rerevved::host_mod_match::MatchPending() && rerevved::host_mod_match::Joined(status.state) && !status.game_ready)
    {
        REXLOG_WARN("Lobby content: ready press refused during the mod match");
        rex::ui::PostNotification("You can't ready up", "Your mods are still being matched to the host's. Try again in a moment.");
        return true;
    }
    std::optional<host_settings::LobbyWarning> refusal;
    try
    {
        refusal = ReadyRefusal(status, local);
    }
    catch (...)
    {
        // A peer with custom civilizations is refused when they cannot be compared.
        const auto fingerprint = custom_civilization::LoadedFingerprint();
        try
        {
            refusal = host_settings::CheckLobbyCivilizations(status, fingerprint);
        }
        catch (...)
        {
            return !custom_civilization::IsEmptyFingerprint(fingerprint);
        }
    }
    if (!refusal)
    {
        return false;
    }
    REXLOG_WARN("Lobby content: ready press refused");
    try
    {
        post(*refusal);
    }
    catch (...)
    {
    }
    // Try again in case the first match was refused; this press already told the player.
    (void)rerevved::host_mod_match::RequestMatch(*refusal, true);
    return true;
}

} // namespace rerevved::lobby_content_watch

namespace
{

void postRefusal(const rerevved::host_settings::LobbyWarning& refusal)
{
    REXLOG_WARN("Lobby content: ready press refused");
    rex::ui::PostNotification("You can't ready up", refusal.message);
}

} // namespace

bool RefuseLobbyReady()
try
{
    return rerevved::lobby_content_watch::RefuseReady(rex::session_data::Current(), rerevved::host_settings::LocalSettings, postRefusal);
}
catch (...)
{
    return !rerevved::custom_civilization::IsEmptyFingerprint(rerevved::custom_civilization::LoadedFingerprint());
}
