#pragma once

// Host session data supplies each game's gameplay policy and rule identity.
// This model does not access guest memory. LocalSettings samples preferences
// and accepted mod metadata in gameplay_session_settings.cpp.

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <rex/session_data.h>
#include <rex/system/mod_script.h>

namespace rerevved::host_settings
{

constexpr int32_t kMaxAiCivilizations     = 6;
constexpr int32_t kDefaultAiCivilizations = 4;

struct ModRef
{
    std::string id;
    std::string version;
    // Shown in warnings only; never compared.
    std::string displayName;
    // Lower loads first. Never compared: the rules digest covers order.
    uint32_t order = 0;
};

struct LocalModSnapshot
{
    bool                    complete = true;
    std::vector<ModRef>     mods;
    bool                    rulesDigestPresent = false;
    std::array<uint8_t, 32> rulesDigest{};
};

struct HostSettings
{
    int32_t             aiCivilizations = kDefaultAiCivilizations;
    std::vector<ModRef> mods;
    // The channel could not hold the full mod list; only a prefix was sent.
    bool                    modsTruncated            = false;
    bool                    ragingBarbarians         = false;
    bool                    oneCityChallenge         = false;
    int32_t                 resources                = 0; // resource_settings::Mode
    int32_t                 aiResearchBonusPercent   = 0;
    int32_t                 aiProductionBonusPercent = 0;
    int32_t                 aiGoldBonusPercent       = 0;
    int32_t                 aiFoodBonusPercent       = 0;
    int32_t                 aiCultureBonusPercent    = 0;
    int32_t                 technologyCostMultiplier = 1;
    int32_t                 dominationMinimumTurns   = 10;
    int32_t                 combatSpeed              = 0; // 0 normal, 1 fast. Presentation only.
    int32_t                 turnLimit                = 0;
    int32_t                 startingEra              = 0;
    int32_t                 multiplayerAiDifficulty  = 2; // Native difficulty: King 2, Emperor 3 or Deity 4.
    bool                    skipSpaceshipScenes      = false;
    int32_t                 unitMovement             = 0;     // gameplay_fixes::UnitMovement: 0 normal, 1 fast, 2 instant. Presentation only.
    bool                    alwaysAtWar              = false; // Local-only, never serialized.
    bool                    gotwCustomWeek           = false;
    uint32_t                gotwWeek                 = 0; // Zero when the native week applies.
    uint32_t                gotwSeed                 = 0; // Zero when the native seed applies.
    bool                    gotwCustomCivilization   = false;
    uint32_t                gotwCivilization         = 0; // Zero when the native civilization applies.
    bool                    gotwStandardRules        = true;
    bool                    gotwAllowSaving          = false; // Local-only practice permission, never serialized.
    bool                    rulesDigestPresent       = false;
    std::array<uint8_t, 32> rulesDigest{}; // SHA-256 of accepted normalized rule content.
    // All zero when none.
    std::array<uint8_t, 32> civilizationDigest{};
};

// Format 10 has a fixed gameplay header and optional content digest, followed
// by sorted mods with length-prefixed id, version and display name fields and
// a load-order rank byte. When gameplay bit 0x40 is set, a non-empty custom
// civilization fingerprint follows the content digest. Ranks number the sent
// mods from 0 in load order.
// Normalize local selections before publication. Decode rejects noncanonical values.
// The local-only Game of the Week civilization is never serialized.
// Gameplay bit 0x20 must equal Raging bit 0x01: peers must support capital grace.
// Domination turns are 5 or 10; turn limit and starting era are indices 0-4, multiplayer AI difficulty 2-4,
// spaceship scene skip 0-1, unit movement 0-2 and technology cost multiplier 1-100 (the last header byte).
std::vector<uint8_t> Encode(const HostSettings& settings);

HostSettings Normalize(HostSettings settings, bool networkGame = true);
// Empty for old/unknown versions, malformed fields, short/trailing bytes,
// mods not in strictly ascending id order or ranks that are not 0 to count-1 once each.
std::optional<HostSettings> Decode(std::span<const uint8_t> bytes);

enum class SnapshotState
{
    Local,
    Host,
    Received,
    Pending,
    Missing,
    Incompatible,
};

struct GameSnapshot
{
    SnapshotState               state = SnapshotState::Missing;
    std::optional<HostSettings> settings;
    std::string                 diagnostic;
};

enum class ContentMismatch
{
    None,
    Mods,          // A list is truncated or the loadouts differ.
    Rules,         // The content digest is missing on either side or different.
    Civilizations, // The custom civilization fingerprints differ; the empty one is a value.
};

// The lobby warning runs the same comparison as game-start admission.
ContentMismatch CompareContent(const HostSettings& host, const HostSettings& local);

struct LobbyWarning
{
    std::string title;
    std::string message;
};

// Lobby bytes are not game-ready data, so a mismatch here only warns; admission still decides at game start.
std::optional<LobbyWarning> CheckLobbyContent(const rex::session_data::Status& status, const HostSettings& local);

// While the host's snapshot is pending, a peer with a non-empty `local` is told
// to wait; one with none is not.
std::optional<LobbyWarning> CheckLobbyCivilizations(const rex::session_data::Status& status, const std::array<uint8_t, 32>& local);

// Call after SDK PrepareForGame/WaitForHostData, before freezing gameplay settings.
// Treat the returned owned value as immutable. No local gameplay fallback is
// returned if the network fails or mod content is unverified or different.
GameSnapshot ResolveForGame(bool                             networkGame,
                            const rex::session_data::Status& status,
                            const HostSettings&              local);

// Publish after each accepted loadout transaction. Readers copy the snapshot
// instead of consulting the live catalog, which a rescan can replace.
// Identities and digest are replaced together. LocalSettings reads them once.
void             PublishLocalModSnapshot(LocalModSnapshot snapshot);
void             InvalidateLocalModSnapshot() noexcept;
LocalModSnapshot LocalModSnapshotForSettings();

// This machine's gameplay preferences and accepted mod metadata.
HostSettings LocalSettings();

// Truncated host mod lists report that the full comparison was unavailable and
// never return an empty mismatch string.
std::string DescribeModMismatch(const std::vector<ModRef>& host,
                                const std::vector<ModRef>& local,
                                bool                       hostTruncated = false);

// Content without a script participates in the same loadout and digest.
constexpr bool CanMatchPayload(rex::system::ModPayloadKind kind)
{
    return kind == rex::system::ModPayloadKind::kLua || kind == rex::system::ModPayloadKind::kNone;
}

struct InstalledMod
{
    std::string id;
    std::string version;
    std::string displayName;
    bool        matchable = false;
    bool        usable    = false; // Discovery accepted the package.
};

struct MatchPlan
{
    // In the host's load order. Valid only while problem is empty.
    std::vector<std::string> ids;
    std::string              problem;
};

// localNativeActive: a non-Lua mod runs here, which only a restart can turn off.
MatchPlan PlanHostMatch(const HostSettings& host, const std::vector<InstalledMod>& installed, bool localNativeActive);

} // namespace rerevved::host_settings
