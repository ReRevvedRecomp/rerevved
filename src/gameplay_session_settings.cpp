#include "gameplay_session_settings.h"
#include "ai_economy_settings.h"
#include "custom_achievements.h"
#include "custom_civilization_definition.h"
#include "gameplay_fixes.h"
#include "gotw_settings.h"
#include "mod_script_rules.h"
#include "occ_settings.h"
#include "raging_barbarians_settings.h"
#include "resource_settings.h"

#include <chrono>
#include <mutex>
#include <utility>

#include <rex/cvar.h>
#include <rex/runtime.h>
#include <rex/session_data.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace rerevved::host_settings
{

HostSettings LocalSettings()
{
    const auto   boundary = gameplay_session::LockRuleBoundary();
    HostSettings settings;
    settings.aiCivilizations          = rex::cvar::Query<int32_t>("ai_civilizations");
    settings.ragingBarbarians         = rex::cvar::Query<bool>("raging_barbarians");
    settings.oneCityChallenge         = rex::cvar::Query<bool>("one_city_challenge");
    settings.resources                = rex::cvar::Query<int32_t>("resources");
    settings.aiResearchBonusPercent   = rex::cvar::Query<int32_t>("ai_research_bonus_percent");
    settings.aiProductionBonusPercent = rex::cvar::Query<int32_t>("ai_production_bonus_percent");
    settings.aiGoldBonusPercent       = rex::cvar::Query<int32_t>("ai_gold_bonus_percent");
    settings.aiFoodBonusPercent       = rex::cvar::Query<int32_t>("ai_food_bonus_percent");
    settings.aiCultureBonusPercent    = rex::cvar::Query<int32_t>("ai_culture_bonus_percent");
    settings.technologyCostMultiplier = rex::cvar::Query<int32_t>("technology_cost_multiplier");
    gameplay_fixes::ParseDominationMinimumTurns(rex::cvar::Query<std::string>("domination_min_turns"), settings.dominationMinimumTurns);
    settings.combatSpeed             = rex::cvar::Query<std::string>("combat_speed") == "fast";
    settings.turnLimit               = gameplay_fixes::ParseTurnLimit(rex::cvar::Query<std::string>("turn_limit"));
    settings.startingEra             = gameplay_fixes::ParseStartingEra(rex::cvar::Query<std::string>("starting_era"));
    settings.multiplayerAiDifficulty = gameplay_fixes::ParseMultiplayerAiDifficulty(rex::cvar::Query<std::string>("multiplayer_ai_difficulty"));
    settings.skipSpaceshipScenes     = !rex::cvar::Query<bool>("spaceship_scenes");
    settings.unitMovement            = static_cast<int32_t>(gameplay_fixes::ParseUnitMovement(rex::cvar::Query<std::string>("unit_movement")));
    settings.alwaysAtWar             = rex::cvar::Query<bool>("always_at_war");
    settings.gotwCustomWeek          = rex::cvar::Query<bool>("gotw_custom_week");
    settings.gotwStandardRules       = rex::cvar::Query<bool>("gotw_standard_rules");
    settings.gotwAllowSaving         = rex::cvar::Query<bool>("gotw_allow_saving");
    if (settings.gotwCustomWeek)
    {
        settings.gotwCustomWeek = gotw::ParseWeek(rex::cvar::Query<std::string>("gotw_week"), settings.gotwWeek);
        settings.gotwSeed       = settings.gotwCustomWeek ? gotw::SeedForWeek(settings.gotwWeek) : 0;
    }
    settings.gotwCustomCivilization = rex::cvar::Query<bool>("gotw_custom_civilization");
    if (settings.gotwCustomCivilization)
    {
        const auto civilization         = rex::cvar::Query<int32_t>("gotw_civilization");
        settings.gotwCustomCivilization = civilization >= 0 && gotw::IsValidCivilization(static_cast<uint32_t>(civilization));
        settings.gotwCivilization       = settings.gotwCustomCivilization ? static_cast<uint32_t>(civilization) : 0;
    }
    auto metadata               = LocalModSnapshotForSettings();
    settings.mods               = std::move(metadata.mods);
    settings.rulesDigestPresent = metadata.rulesDigestPresent;
    settings.rulesDigest        = metadata.rulesDigest;
    settings.modsTruncated      = !metadata.complete;
    settings.civilizationDigest = custom_civilization::LoadedFingerprint();
    return settings;
}

} // namespace rerevved::host_settings

namespace rerevved::gameplay_session
{
namespace
{

// Apple libc++ has no std::atomic<std::shared_ptr>.
std::mutex                                         networkSettingsMutex;
std::shared_ptr<const host_settings::HostSettings> networkSettings;
std::recursive_mutex                               ruleBoundary;
thread_local bool                                  blocked = false;
thread_local bool                                  active  = false;

void StoreNetworkSettings(std::shared_ptr<const host_settings::HostSettings> next) noexcept
{
    std::lock_guard lock(networkSettingsMutex);
    networkSettings = std::move(next);
}

struct WeeklyAttempt
{
    bool                        active = false;
    uint32_t                    setup  = 0;
    std::optional<int32_t>      mode;
    host_settings::GameSnapshot snapshot;
    // gotw::ForGame().launch before the seed latch that follows this attempt.
    uint64_t launchBefore = 0;
};

WeeklyAttempt weeklyAttempt;

struct StagedAdmission
{
    bool                                active = false;
    uint32_t                            setup  = 0;
    int32_t                             mode   = 0;
    std::optional<std::vector<uint8_t>> stamp;
    host_settings::GameSnapshot         snapshot;
};

StagedAdmission stagedAdmission;
// Week latched by the weekly attempt consumed by the last accepted Game of the Week
// Prepare call, or 0 if none.
uint32_t acceptedWeeklyWeek = 0;

host_settings::GameSnapshot captureSettings(bool networkGame)
{
    const auto local = host_settings::LocalSettings();
    if (networkGame)
    {
        rex::session_data::PrepareForGame();
        const auto status = rex::session_data::WaitForHostData(std::chrono::seconds{ 15 });
        return host_settings::ResolveForGame(true, status, local);
    }
    return host_settings::ResolveForGame(false, {}, local);
}

std::optional<std::vector<uint8_t>> currentStamp()
{
    const auto status = rex::session_data::Current();
    if ((status.state != rex::session_data::State::kHost && status.state != rex::session_data::State::kReceived) || !status.game_ready)
    {
        return std::nullopt;
    }
    auto       stamp = status.bytes;
    const auto local = host_settings::Encode(host_settings::LocalSettings());
    stamp.insert(stamp.end(), local.begin(), local.end());
    return stamp;
}

std::optional<host_settings::GameSnapshot> takeStagedAdmission(uint32_t setup, int32_t mode, detail::StampProvider stamp)
{
    auto       staged = std::exchange(stagedAdmission, {});
    const bool bound  = staged.active && staged.setup == setup && staged.mode == mode;
    if (!bound || !staged.snapshot.settings)
    {
        return std::nullopt;
    }
    if (stamp != nullptr)
    {
        const auto now = stamp();
        if (!now || !staged.stamp || *now != *staged.stamp)
        {
            return std::nullopt;
        }
    }
    return std::move(staged.snapshot);
}

} // namespace

host_settings::GameSnapshot Prepare(bool networkGame, uint32_t setup, int32_t mode)
{
    return detail::Prepare(networkGame, setup, mode, captureSettings, currentStamp);
}

Admission AdmitNetworkGame(uint32_t setup, int32_t mode)
{
    return detail::AdmitNetworkGame(setup, mode, captureSettings, currentStamp);
}

Admission detail::AdmitNetworkGame(uint32_t setup, int32_t mode, SnapshotProvider capture, StampProvider stamp)
{
    const auto boundary = LockRuleBoundary();
    stagedAdmission     = {};
    if (ClassifySetupMode(mode) != SetupKind::Network)
    {
        return { false, "This game setup is unavailable or not supported" };
    }
    // Host data arriving during a capture changes the stamp, so a second capture is normal.
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        const auto stampBefore = stamp != nullptr ? stamp() : std::nullopt;
        auto       snapshot    = capture(true);
        if (!snapshot.settings)
        {
            return { false, std::move(snapshot.diagnostic) };
        }
        const auto stampAfter = stamp != nullptr ? stamp() : std::nullopt;
        if (stampBefore == stampAfter)
        {
            stagedAdmission = { true, setup, mode, stampAfter, std::move(snapshot) };
            return { true, {} };
        }
    }
    return { false, "The host's game settings changed while they were being checked" };
}

host_settings::GameSnapshot detail::Prepare(bool networkGame, uint32_t setup, int32_t mode, SnapshotProvider capture, StampProvider stamp)
{
    const auto boundary = LockRuleBoundary();
    const auto kind     = ClassifySetupMode(mode);
    acceptedWeeklyWeek  = 0;
    if (kind == SetupKind::Load)
    {
        return { host_settings::SnapshotState::Missing, {}, "Loaded games use their saved gameplay settings" };
    }
    if (weeklyAttempt.active && (mode == 2 || (weeklyAttempt.setup == setup && weeklyAttempt.mode == std::optional{ mode })))
    {
        const bool matches  = weeklyAttempt.setup == setup && weeklyAttempt.mode == std::optional{ 2 } && mode == 2 && !networkGame;
        auto       snapshot = matches ? std::move(weeklyAttempt.snapshot) : host_settings::GameSnapshot{};
        // The seed latch runs between PrepareWeekly and this call, advancing the launch
        // counter by one for its setup. Only that latch belongs to this attempt.
        const auto latched = gotw::ForGame();
        if (matches && snapshot.settings && latched.launch == weeklyAttempt.launchBefore + 1 && latched.setup == setup)
        {
            acceptedWeeklyWeek = latched.week;
        }
        weeklyAttempt = {};
        if (!matches)
        {
            StoreNetworkSettings(nullptr);
        }
        if (!snapshot.settings && snapshot.diagnostic.empty())
        {
            snapshot.diagnostic = "This week's gameplay settings could not be prepared for this setup";
        }
        return snapshot;
    }
    weeklyAttempt = {};
    StoreNetworkSettings(nullptr);
    if (kind == SetupKind::Unknown || networkGame != (kind == SetupKind::Network))
    {
        stagedAdmission = {};
        return { host_settings::SnapshotState::Missing, {}, "This game setup is unavailable or not supported" };
    }
    if (networkGame)
    {
        if (auto admitted = takeStagedAdmission(setup, mode, stamp))
        {
            return std::move(*admitted);
        }
    }
    else
    {
        stagedAdmission = {};
    }
    return capture(networkGame);
}

std::optional<host_settings::HostSettings> PrepareWeekly(uint32_t setup, std::optional<int32_t> mode) noexcept
{
    return detail::PrepareWeekly(setup, mode, captureSettings);
}

std::optional<host_settings::HostSettings> detail::PrepareWeekly(uint32_t setup, std::optional<int32_t> mode, SnapshotProvider capture) noexcept
try
{
    const auto boundary = LockRuleBoundary();
    StoreNetworkSettings(nullptr);
    weeklyAttempt              = {};
    weeklyAttempt.active       = true;
    weeklyAttempt.setup        = setup;
    weeklyAttempt.mode         = mode;
    weeklyAttempt.launchBefore = gotw::ForGame().launch;
    if (mode != std::optional{ 2 } || !capture)
    {
        return std::nullopt;
    }
    try
    {
        weeklyAttempt.snapshot = capture(false);
        Publish(weeklyAttempt.snapshot, false);
        return weeklyAttempt.snapshot.settings;
    }
    catch (...)
    {
        // Outer setup must reject allocation failures during capture or publication.
        weeklyAttempt.snapshot = {};
        StoreNetworkSettings(nullptr);
        return std::nullopt;
    }
}
catch (...)
{
    return std::nullopt;
}

uint32_t AcceptedWeeklyWeek() noexcept
{
    const auto boundary = LockRuleBoundary();
    return acceptedWeeklyWeek;
}

std::unique_lock<std::recursive_mutex> LockRuleBoundary()
{
    return std::unique_lock(ruleBoundary);
}

std::unique_lock<std::recursive_mutex> TryLockRuleBoundary()
{
    return std::unique_lock(ruleBoundary, std::try_to_lock);
}

namespace
{

bool networkByte()
{
    auto*              kernel  = REX_KERNEL_STATE();
    auto*              memory  = kernel ? kernel->memory() : nullptr;
    constexpr uint32_t address = 0x8314F10B;
    auto*              heap    = memory ? memory->LookupHeap(address) : nullptr;
    return heap &&
           (static_cast<uint32_t>(heap->QueryRangeAccess(address, address)) & static_cast<uint32_t>(rex::memory::PageAccess::kReadOnly)) != 0 &&
           *memory->TranslateVirtual<const uint8_t*>(address) != 0;
}

} // namespace

bool NetworkGameActive() noexcept
try
{
    return networkByte();
}
catch (...)
{
    return false;
}

bool RuleReplacementAllowed() noexcept
try
{
    const bool network = networkByte();
    return rex::session_data::Current().state == rex::session_data::State::kNone ||
           (!network && !ForNetworkGame());
}
catch (...)
{
    return false;
}

void Publish(const host_settings::GameSnapshot& snapshot, bool networkGame)
{
    StoreNetworkSettings(networkGame && snapshot.settings &&
                                 (snapshot.state == host_settings::SnapshotState::Host || snapshot.state == host_settings::SnapshotState::Received)
                             ? std::make_shared<const host_settings::HostSettings>(*snapshot.settings)
                             : nullptr);
}

bool ApplyNewGame(const host_settings::GameSnapshot& snapshot, bool networkGame, int32_t mode)
{
    if (!snapshot.settings)
    {
        return false;
    }
    Publish(snapshot, networkGame);
    const auto& settings      = *snapshot.settings;
    const bool  standardRules = gotw::FreezeStandardRules(mode, settings.gotwStandardRules);
    ai_economy::FreezeForGame(standardRules);
    ai_economy::RestoreForGame(standardRules ? ai_economy::Policy{} : ai_economy::Policy{ settings.aiResearchBonusPercent, settings.aiProductionBonusPercent, settings.aiGoldBonusPercent, settings.aiFoodBonusPercent, settings.aiCultureBonusPercent, settings.technologyCostMultiplier });
    raging_barbarians::RestoreForGame(!standardRules && settings.ragingBarbarians);
    occ::RestoreForGame({ !standardRules && settings.oneCityChallenge, occ::kMinimumPopulation });
    // The effective AI count and latched week are recorded after native setup in RunNativeNewGameSetup.
    if (mode != 2)
    {
        gotw::EndPractice();
    }
    custom_achievements::BeginNewGame(!standardRules && settings.oneCityChallenge, mode == 2 && !gotw::ForGame().practice);
    gameplay_fixes::NoteNewGame();
    gameplay_fixes::RestoreTurnLimit(mode == 2 ? gameplay_fixes::kTurnLimitNative : settings.turnLimit);
    // Game of the Week keeps its native era; the hook applies this only during native setup.
    gameplay_fixes::RestoreStartingEra(mode == 2 ? gameplay_fixes::kStartingEraNative : settings.startingEra);
    gameplay_fixes::RestoreAlwaysAtWar(!networkGame && mode != 2 && settings.alwaysAtWar);
    // Only network setup reads this; every peer uses the host's value.
    gameplay_fixes::RestoreMultiplayerAiDifficulty(settings.multiplayerAiDifficulty);
    SuspendModRulesForGame(standardRules);
    return standardRules;
}

std::shared_ptr<const host_settings::HostSettings> ForNetworkGame() noexcept
{
    std::lock_guard lock(networkSettingsMutex);
    return networkSettings;
}

void ResetOnLoad(LoadCase loadCase) noexcept
try
{
    // Saved policies remain authoritative on load. A new network game must
    // authenticate its own snapshot rather than reuse the previous session.
    const auto boundary = LockRuleBoundary();
    if (loadCase != LoadCase::NetworkRestore)
    {
        StoreNetworkSettings(nullptr);
    }
    weeklyAttempt      = {};
    acceptedWeeklyWeek = 0;
    stagedAdmission    = {};
    SuspendModRulesForGame(false);
}
catch (...)
{
    // No exception may escape a guest load boundary.
}

int32_t RestoreNetworkPolicy(const host_settings::HostSettings* host) noexcept
try
{
    const auto boundary = LockRuleBoundary();
    ai_economy::RestoreForGame(host ? ai_economy::Policy{ host->aiResearchBonusPercent, host->aiProductionBonusPercent, host->aiGoldBonusPercent, host->aiFoodBonusPercent, host->aiCultureBonusPercent, host->technologyCostMultiplier } : ai_economy::Policy{});
    raging_barbarians::RestoreForGame(host && host->ragingBarbarians);
    occ::RestoreForGame({ host && host->oneCityChallenge, occ::kMinimumPopulation });
    // NoteGameLoad has cleared both; a restored minimum stands in for the shortened one.
    gameplay_fixes::RestoreTurnLimit(host ? host->turnLimit : gameplay_fixes::kTurnLimitNative);
    gameplay_fixes::RestoreDominationMinimum(host ? host->dominationMinimumTurns : 0);
    return host ? static_cast<int32_t>(resource_settings::FromConfig(host->resources)) : static_cast<int32_t>(resource_settings::Mode::Normal);
}
catch (...)
{
    return static_cast<int32_t>(resource_settings::Mode::Normal);
}

SetupGate::SetupGate(bool admitted, bool newGame) noexcept
: previousBlocked(std::exchange(blocked, !admitted))
, previousActive(std::exchange(active, admitted && newGame))
{
}

SetupGate::~SetupGate()
{
    blocked = previousBlocked;
    active  = previousActive;
}

bool SetupBlocked() noexcept
{
    return blocked;
}

bool SetupActive() noexcept
{
    return active;
}

} // namespace rerevved::gameplay_session
