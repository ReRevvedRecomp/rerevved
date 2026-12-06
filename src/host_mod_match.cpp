#include "host_mod_match.h"

#include "gameplay_session_settings.h"

#include <algorithm>
#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <utility>

#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/notifications.h>

namespace rerevved::host_mod_match
{

namespace
{

constexpr const char* kCantMatchTitle = "Can't match the host's mods";

std::atomic<bool> active{ false };
std::atomic<bool> matchQueued{ false };
std::atomic<bool> matchLoud{ false };
std::atomic<bool> restoreQueued{ false };
std::atomic<bool> matchRunning{ false };

std::mutex                      hooksMutex;
std::shared_ptr<const AppHooks> appHooks;

std::shared_ptr<const AppHooks> currentHooks()
{
    std::lock_guard lock(hooksMutex);
    return appHooks;
}

class GameHost final : public Host
{
public:
    rex::session_data::Status Session() override
    {
        return rex::session_data::Current();
    }

    host_settings::HostSettings Local() override
    {
        return host_settings::LocalSettings();
    }

    std::vector<host_settings::InstalledMod> Installed() override
    {
        std::vector<host_settings::InstalledMod> installed;
        if (auto* runtime = current())
        {
            for (const auto& package : runtime->mod_catalog().packages)
            {
                installed.push_back({ package.id, package.version, package.display_name, package.payload_kind == rex::system::ModPayloadKind::kLua, (package.status == rex::system::ModPackageStatus::kReady || package.status == rex::system::ModPackageStatus::kLoadFailed) && !package.HasBlockingError() });
            }
        }
        return installed;
    }

    bool NativeActive() override
    {
        auto* runtime = current();
        if (!runtime)
        {
            return false;
        }
        const auto& packages = runtime->active_mods_info();
        return std::ranges::any_of(runtime->active_mod_states(), [&](const rex::Runtime::ActiveModState& state)
                                   {
                                       const auto package = std::ranges::find(packages, state.id, &rex::system::ModPackage::id);
                                       return package == packages.end() || package->payload_kind != rex::system::ModPayloadKind::kLua;
                                   });
    }

    bool ReplacementAllowed() override
    {
        return gameplay_session::RuleReplacementAllowed();
    }

    bool InFrontend() override
    {
        const auto hooks = currentHooks();
        return hooks && hooks->inFrontend && hooks->inFrontend();
    }

    std::string ApplyForSession(const std::vector<std::string>& ids) override
    {
        auto* runtime = current();
        if (!runtime)
        {
            return "the game is not running";
        }
        const auto selection = runtime->ValidateModLoadout(ids);
        if (!selection.IsValid())
        {
            return selection.diagnostics.empty() ? std::string("the loadout is not valid") : selection.diagnostics.front().message;
        }
        const auto result = runtime->ApplyModScriptLoadout(selection.packages, ids, false);
        if (result.succeeded())
        {
            return {};
        }
        return result.diagnostics.empty() ? std::string("the loadout was refused") : result.diagnostics.front().message;
    }

    std::string RestoreSaved() override
    {
        auto* runtime = current();
        if (!runtime)
        {
            return "the game is not running";
        }
        // A copy: applying replaces the runtime's own list.
        const std::vector<std::string> saved = runtime->mod_order_ids();
        return ApplyForSession(saved);
    }

    void Notify(const std::string& title, const std::string& message) override
    {
        rex::ui::PostNotification(title, message);
    }

private:
    static rex::Runtime* current()
    {
        auto* kernel = REX_KERNEL_STATE();
        return kernel ? kernel->emulator() : nullptr;
    }
};

bool post(std::function<void()> job) noexcept
try
{
    const auto hooks = currentHooks();
    return hooks && hooks->post && hooks->post(std::move(job));
}
catch (...)
{
    return false;
}

} // namespace

bool Active() noexcept
{
    return active.load(std::memory_order_acquire);
}

bool Joined(rex::session_data::State state) noexcept
{
    using State = rex::session_data::State;
    return state == State::kPending || state == State::kReceived || state == State::kUnavailable;
}

void Match(Host& host, const host_settings::LobbyWarning& fallback, bool quiet)
{
    const auto fail = [&](const std::string& title, const std::string& message)
    {
        if (!quiet)
        {
            host.Notify(title, message);
        }
    };

    // Game setup can hold the boundary for its whole wait on the host; the UI thread must not join that wait.
    const auto boundary = gameplay_session::TryLockRuleBoundary();
    if (!boundary.owns_lock())
    {
        fail(fallback.title, fallback.message);
        return;
    }
    const auto status = host.Session();
    if (status.state != rex::session_data::State::kReceived || status.game_ready)
    {
        return;
    }
    const auto wanted = host_settings::Decode(status.bytes);
    if (!wanted)
    {
        fail(fallback.title, fallback.message);
        return;
    }
    if (host_settings::CompareContent(*wanted, host.Local()) == host_settings::ContentMismatch::None)
    {
        return;
    }
    const auto plan = host_settings::PlanHostMatch(*wanted, host.Installed(), host.NativeActive());
    if (!plan.problem.empty())
    {
        REXLOG_WARN("Host mods: not matched: {}", plan.problem);
        fail(kCantMatchTitle, plan.problem + ".");
        return;
    }
    if (!host.ReplacementAllowed())
    {
        REXLOG_WARN("Host mods: not matched: mods are locked");
        fail(fallback.title, fallback.message);
        return;
    }
    if (const std::string error = host.ApplyForSession(plan.ids); !error.empty())
    {
        REXLOG_WARN("Host mods: not matched: {}", error);
        fail(kCantMatchTitle, error + ".");
        return;
    }
    active.store(true, std::memory_order_release);
    if (host_settings::CompareContent(*wanted, host.Local()) != host_settings::ContentMismatch::None)
    {
        std::string error;
        try
        {
            error = host.RestoreSaved();
        }
        catch (...)
        {
            error = "the saved loadout could not be applied";
        }
        // A failed return keeps the flag, so leaving the session tries once more.
        active.store(!error.empty(), std::memory_order_release);
        REXLOG_WARN("Host mods: not matched: mod content differs from the host's{}{}", error.empty() ? "" : "; restore failed: ", error);
        if (!error.empty())
        {
            host.Notify(kCantMatchTitle, "Your copy of a mod differs from the host's, and your own mods did not come back on. Restart the game.");
            return;
        }
        fail(kCantMatchTitle, "Your copy of a mod differs from the host's. Reinstall the host's mods to play this game.");
        return;
    }
    REXLOG_INFO("Host mods: matched {} for this session", plan.ids.size());
    host.Notify("Mods matched to the host",
                plan.ids.empty() ? "Your mods are off for this game. They return when you leave."
                                 : "The host's " + std::to_string(plan.ids.size()) + (plan.ids.size() == 1 ? " mod is" : " mods are") +
                                       " on for this game. Your own mods return when you leave.");
}

void Restore(Host& host)
{
    const auto boundary = gameplay_session::TryLockRuleBoundary();
    if (!boundary.owns_lock() || !Active() || host.Session().state != rex::session_data::State::kNone || !host.InFrontend() || !host.ReplacementAllowed())
    {
        return;
    }
    // One attempt: a loadout the runtime refuses now is refused on every retry.
    std::string error;
    try
    {
        error = host.RestoreSaved();
    }
    catch (...)
    {
        error = "the saved loadout could not be applied";
    }
    active.store(false, std::memory_order_release);
    if (!error.empty())
    {
        REXLOG_WARN("Host mods: saved mods not restored: {}", error);
        host.Notify("Your mods were not restored", "Restart the game to get your own mods back.");
        return;
    }
    REXLOG_INFO("Host mods: saved mods restored");
}

void SetAppHooks(AppHooks hooks)
{
    auto            shared = std::make_shared<const AppHooks>(std::move(hooks));
    std::lock_guard lock(hooksMutex);
    appHooks = std::move(shared);
}

bool MatchPending() noexcept
{
    return matchQueued.load(std::memory_order_acquire) || matchRunning.load(std::memory_order_acquire);
}

bool RequestMatch(const host_settings::LobbyWarning& fallback, bool quiet)
{
    if (!quiet)
    {
        matchLoud.store(true, std::memory_order_release);
    }
    if (matchQueued.exchange(true, std::memory_order_acq_rel))
    {
        return true;
    }
    bool queued = false;
    try
    {
        queued = post([fallback]
                      {
                          // Raised before the queue flag drops, so MatchPending never reads a gap.
                          matchRunning.store(true, std::memory_order_release);
                          matchQueued.store(false, std::memory_order_release);
                          try
                          {
                              GameHost host;
                              Match(host, fallback, !matchLoud.exchange(false, std::memory_order_acq_rel));
                          }
                          catch (...)
                          {
                              REXLOG_ERROR("Host mods: the match failed");
                          }
                          matchRunning.store(false, std::memory_order_release);
                      });
    }
    catch (...)
    {
    }
    if (!queued)
    {
        matchQueued.store(false, std::memory_order_release);
        matchLoud.store(false, std::memory_order_release);
    }
    return queued;
}

void RequestRestore()
{
    if (!Active() || restoreQueued.exchange(true, std::memory_order_acq_rel))
    {
        return;
    }
    const bool queued = post([]
                             {
                                 restoreQueued.store(false, std::memory_order_release);
                                 try
                                 {
                                     GameHost host;
                                     Restore(host);
                                 }
                                 catch (...)
                                 {
                                     REXLOG_ERROR("Host mods: the restore failed");
                                 }
                             });
    if (!queued)
    {
        restoreQueued.store(false, std::memory_order_release);
    }
}

void RestoreBeforeHosting(std::chrono::milliseconds limit) noexcept
try
{
    // A match still in flight for the session just left runs first: UI jobs keep their order.
    if (!Active() && !MatchPending())
    {
        return;
    }
    // A dropped job breaks the promise, which also ends the wait.
    const auto done     = std::make_shared<std::promise<void>>();
    const auto late     = std::make_shared<std::atomic<bool>>(false);
    auto       finished = done->get_future();
    const bool queued   = post([done, late]
                               {
                                 try
                                 {
                                     // After the wait gave up the lobby describes the loadout as it was.
                                     if (!late->load(std::memory_order_acquire))
                                     {
                                         GameHost host;
                                         Restore(host);
                                     }
                                 }
                                 catch (...)
                                 {
                                     REXLOG_ERROR("Host mods: the restore failed");
                                 }
                                 done->set_value();
                               });
    if (queued && finished.wait_for(limit) != std::future_status::ready)
    {
        late->store(true, std::memory_order_release);
    }
    if (Active())
    {
        REXLOG_WARN("Host mods: saved mods not restored before hosting");
    }
}
catch (...)
{
}

} // namespace rerevved::host_mod_match
