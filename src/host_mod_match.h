#pragma once

#include "host_settings.h"

#include <chrono>
#include <functional>
#include <string>
#include <vector>

#include <rex/session_data.h>

namespace rerevved::host_mod_match
{

inline constexpr std::string_view kLockedReason = "Your mods follow the host's while you are in their game.";

class Host
{
public:
    virtual ~Host() = default;

    virtual rex::session_data::Status                Session()            = 0;
    virtual host_settings::HostSettings              Local()              = 0;
    virtual std::vector<host_settings::InstalledMod> Installed()          = 0;
    virtual bool                                     NativeActive()       = 0;
    virtual bool                                     ReplacementAllowed() = 0;
    virtual bool                                     InFrontend()         = 0;
    // Both return an empty string on success, otherwise the reason.
    virtual std::string ApplyForSession(const std::vector<std::string>& ids)         = 0;
    virtual std::string RestoreSaved()                                               = 0;
    virtual void        Notify(const std::string& title, const std::string& message) = 0;
};

// Any thread.
bool Active() noexcept;

bool Joined(rex::session_data::State state) noexcept;

// UI thread. quiet drops the failure post for a caller that already told the player.
void Match(Host& host, const host_settings::LobbyWarning& fallback, bool quiet);

// UI thread.
void Restore(Host& host);

struct AppHooks
{
    // False when the job was not queued.
    std::function<bool(std::function<void()>)> post;
    // Any thread.
    std::function<bool()> inFrontend;
};

void SetAppHooks(AppHooks hooks);

// Any thread. RequestMatch returns false when nothing was queued.
bool RequestMatch(const host_settings::LobbyWarning& fallback, bool quiet);
void RequestRestore();

// Any thread.
bool MatchPending() noexcept;

// Any thread but the UI thread: it waits on a UI job.
void RestoreBeforeHosting(std::chrono::milliseconds limit) noexcept;

} // namespace rerevved::host_mod_match
