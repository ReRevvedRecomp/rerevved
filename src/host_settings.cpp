#include "host_settings.h"

#include "ai_economy_settings.h"
#include "gameplay_fixes.h"
#include "gotw_settings.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>

namespace rerevved::host_settings
{

namespace
{

// Gate built-in gameplay semantics as well as the serialized field layout.
constexpr uint8_t kFormatVersion    = 10;
constexpr uint8_t kTruncatedFlag    = 0x01;
constexpr uint8_t kCapitalGraceFlag = 0x20;
constexpr size_t  kHeaderSize       = 27;
constexpr size_t  kMaxFieldLength   = 255;
constexpr size_t  kMaxModCount      = 255;
constexpr size_t  kMaxListedIssues  = 4;

std::mutex                              localModsMutex;
std::shared_ptr<const LocalModSnapshot> localModSnapshot;
std::atomic<bool>                       localModSnapshotInvalid{ false };

int32_t clampAi(int32_t value)
{
    return std::clamp(value, int32_t{ 0 }, kMaxAiCivilizations);
}

size_t encodedSize(const ModRef& mod)
{
    return 4 + mod.id.size() + mod.version.size() + mod.displayName.size();
}

bool fitsFields(const ModRef& mod)
{
    return !mod.id.empty() && mod.id.size() <= kMaxFieldLength && mod.version.size() <= kMaxFieldLength &&
           mod.displayName.size() <= kMaxFieldLength;
}

void appendField(std::vector<uint8_t>& out, const std::string& text)
{
    out.push_back(static_cast<uint8_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
}

bool readField(std::span<const uint8_t> bytes, size_t& offset, std::string& text)
{
    if (offset >= bytes.size())
    {
        return false;
    }
    const size_t length = bytes[offset++];
    if (bytes.size() - offset < length)
    {
        return false;
    }
    text.assign(reinterpret_cast<const char*>(bytes.data() + offset), length);
    offset += length;
    return true;
}

const ModRef* findMod(const std::vector<ModRef>& mods, const std::string& id)
{
    const auto it = std::ranges::find(mods, id, &ModRef::id);
    return it == mods.end() ? nullptr : &*it;
}

const std::string& shownName(const ModRef* local, const ModRef* host, const std::string& id)
{
    if (local != nullptr && !local->displayName.empty())
    {
        return local->displayName;
    }
    if (host != nullptr && !host->displayName.empty())
    {
        return host->displayName;
    }
    return id;
}

} // namespace

HostSettings Normalize(HostSettings settings, bool networkGame)
{
    settings.aiCivilizations = std::clamp(settings.aiCivilizations, int32_t{ 0 }, kMaxAiCivilizations);
    if (settings.resources != 0 && settings.resources != 1 && settings.resources != 3)
    {
        settings.resources = 0;
    }
    for (int32_t* bonus : { &settings.aiResearchBonusPercent, &settings.aiProductionBonusPercent, &settings.aiGoldBonusPercent, &settings.aiFoodBonusPercent, &settings.aiCultureBonusPercent })
    {
        *bonus = std::clamp(*bonus, 0, ai_economy::kMaxBonusPercent);
    }
    if (settings.dominationMinimumTurns != 5 && settings.dominationMinimumTurns != 10)
    {
        settings.dominationMinimumTurns = 10;
    }
    settings.technologyCostMultiplier = std::clamp(settings.technologyCostMultiplier, 1, ai_economy::kMaxTechnologyCostMultiplier);
    settings.combatSpeed              = settings.combatSpeed == 1 ? 1 : 0;
    settings.unitMovement             = std::clamp(settings.unitMovement, int32_t{ 0 }, int32_t{ 2 });
    if (!settings.gotwCustomWeek || !gotw::IsValidWeek(settings.gotwWeek))
    {
        settings.gotwCustomWeek = false;
        settings.gotwWeek       = 0;
        settings.gotwSeed       = 0;
    }
    else
    {
        settings.gotwSeed = gotw::SeedForWeek(settings.gotwWeek);
    }
    // The civilization is local-only and has no wire field, so network games drop it.
    if (networkGame || !settings.gotwCustomCivilization || !gotw::IsValidCivilization(settings.gotwCivilization))
    {
        settings.gotwCustomCivilization = false;
        settings.gotwCivilization       = 0;
    }
    settings.gotwAllowSaving = !networkGame && settings.gotwAllowSaving;
    if (!settings.rulesDigestPresent)
    {
        settings.rulesDigest.fill(0);
    }
    return settings;
}

void PublishLocalModSnapshot(LocalModSnapshot snapshot)
{
    if (!snapshot.rulesDigestPresent)
    {
        snapshot.rulesDigest.fill(0);
    }
    auto             published = std::make_shared<const LocalModSnapshot>(std::move(snapshot));
    std::scoped_lock lock(localModsMutex);
    localModSnapshot = std::move(published);
    localModSnapshotInvalid.store(false);
}

void InvalidateLocalModSnapshot() noexcept
{
    localModSnapshotInvalid.store(true);
}

LocalModSnapshot LocalModSnapshotForSettings()
{
    std::shared_ptr<const LocalModSnapshot> snapshot;
    {
        std::scoped_lock lock(localModsMutex);
        snapshot = localModSnapshot;
    }
    auto result     = snapshot ? *snapshot : LocalModSnapshot{};
    result.complete = result.complete && !localModSnapshotInvalid.load();
    return result;
}

void PublishLocalMods(std::vector<ModRef> mods)
{
    LocalModSnapshot snapshot;
    snapshot.mods = std::move(mods);
    PublishLocalModSnapshot(std::move(snapshot));
}

std::vector<ModRef> LocalMods()
{
    return LocalModSnapshotForSettings().mods;
}

std::vector<uint8_t> Encode(const HostSettings& settings)
{
    const auto          normalized = Normalize(settings);
    std::vector<ModRef> mods       = settings.mods;
    // Equal orders keep their list position, so a list built in load order needs no explicit orders.
    std::ranges::stable_sort(mods, {}, &ModRef::order);
    for (size_t index = 0; index < mods.size(); ++index)
    {
        mods[index].order = static_cast<uint32_t>(index);
    }
    std::ranges::stable_sort(mods, {}, &ModRef::id);
    const auto duplicates = std::ranges::unique(mods, {}, &ModRef::id);
    mods.erase(duplicates.begin(), duplicates.end());

    bool   truncated = settings.modsTruncated;
    size_t size      = kHeaderSize + (normalized.rulesDigestPresent ? normalized.rulesDigest.size() : 0);
    size_t kept      = 0;
    for (const ModRef& mod : mods)
    {
        if (kept == kMaxModCount || !fitsFields(mod) || size + encodedSize(mod) > rex::session_data::kMaxBytes)
        {
            truncated = true;
            break;
        }
        size += encodedSize(mod);
        ++kept;
    }

    // Rank only the mods that are sent, so a receiver can check the ranks are complete.
    std::vector<uint32_t> sentOrders;
    for (size_t index = 0; index < kept; ++index)
    {
        sentOrders.push_back(mods[index].order);
    }
    std::ranges::sort(sentOrders);

    std::vector<uint8_t> out;
    out.reserve(size);
    out.push_back(kFormatVersion);
    out.push_back(static_cast<uint8_t>(normalized.aiCivilizations));
    out.push_back(truncated ? kTruncatedFlag : uint8_t{ 0 });
    out.push_back(static_cast<uint8_t>(kept));
    out.push_back(static_cast<uint8_t>((normalized.ragingBarbarians ? 1 : 0) |
                                       (normalized.oneCityChallenge ? 2 : 0) |
                                       (normalized.gotwCustomWeek ? 4 : 0) |
                                       (normalized.gotwStandardRules ? 8 : 0) |
                                       (normalized.rulesDigestPresent ? 16 : 0) |
                                       (normalized.ragingBarbarians ? kCapitalGraceFlag : 0)));
    out.push_back(static_cast<uint8_t>(normalized.resources));
    out.push_back(static_cast<uint8_t>(normalized.aiResearchBonusPercent));
    out.push_back(static_cast<uint8_t>(normalized.aiProductionBonusPercent));
    out.push_back(static_cast<uint8_t>(normalized.aiGoldBonusPercent));
    out.push_back(static_cast<uint8_t>(normalized.aiFoodBonusPercent));
    out.push_back(static_cast<uint8_t>(normalized.aiCultureBonusPercent));
    out.push_back(static_cast<uint8_t>(normalized.dominationMinimumTurns));
    out.push_back(static_cast<uint8_t>(normalized.combatSpeed));
    for (uint32_t value : { normalized.gotwWeek, normalized.gotwSeed })
    {
        for (unsigned shift = 0; shift < 32; shift += 8)
        {
            out.push_back(static_cast<uint8_t>(value >> shift));
        }
    }
    out.push_back(static_cast<uint8_t>(normalized.turnLimit));
    out.push_back(static_cast<uint8_t>(normalized.startingEra));
    out.push_back(static_cast<uint8_t>(normalized.multiplayerAiDifficulty));
    out.push_back(normalized.skipSpaceshipScenes ? 1 : 0);
    out.push_back(static_cast<uint8_t>(normalized.unitMovement));
    out.push_back(static_cast<uint8_t>(normalized.technologyCostMultiplier));
    if (normalized.rulesDigestPresent)
    {
        out.insert(out.end(), normalized.rulesDigest.begin(), normalized.rulesDigest.end());
    }
    for (size_t index = 0; index < kept; ++index)
    {
        appendField(out, mods[index].id);
        appendField(out, mods[index].version);
        appendField(out, mods[index].displayName);
        out.push_back(static_cast<uint8_t>(std::ranges::lower_bound(sentOrders, mods[index].order) - sentOrders.begin()));
    }
    return out;
}

std::optional<HostSettings> Decode(std::span<const uint8_t> bytes)
{
    if (bytes.size() < kHeaderSize || bytes.size() > rex::session_data::kMaxBytes || bytes[0] != kFormatVersion ||
        bytes[1] > kMaxAiCivilizations || (bytes[2] & ~kTruncatedFlag) != 0 || (bytes[4] & ~0x3Fu) != 0 ||
        ((bytes[4] & kCapitalGraceFlag) != 0) != ((bytes[4] & 1) != 0) ||
        (bytes[5] != 0 && bytes[5] != 1 && bytes[5] != 3) || bytes[6] > ai_economy::kMaxBonusPercent || bytes[7] > ai_economy::kMaxBonusPercent ||
        bytes[8] > ai_economy::kMaxBonusPercent || bytes[9] > ai_economy::kMaxBonusPercent || bytes[10] > ai_economy::kMaxBonusPercent ||
        (bytes[11] != 5 && bytes[11] != 10) || bytes[12] > 1 || !gameplay_fixes::IsValidTurnLimit(bytes[21]) ||
        !gameplay_fixes::IsValidStartingEra(bytes[22]) || !gameplay_fixes::IsValidMultiplayerAiDifficulty(bytes[23]) || bytes[24] > 1 || bytes[25] > 2 ||
        bytes[26] < 1 || bytes[26] > ai_economy::kMaxTechnologyCostMultiplier)
    {
        return std::nullopt;
    }

    HostSettings settings;
    settings.aiCivilizations          = clampAi(bytes[1]);
    settings.modsTruncated            = (bytes[2] & kTruncatedFlag) != 0;
    settings.ragingBarbarians         = (bytes[4] & 1) != 0;
    settings.oneCityChallenge         = (bytes[4] & 2) != 0;
    settings.gotwCustomWeek           = (bytes[4] & 4) != 0;
    settings.gotwStandardRules        = (bytes[4] & 8) != 0;
    settings.rulesDigestPresent       = (bytes[4] & 16) != 0;
    settings.resources                = bytes[5];
    settings.aiResearchBonusPercent   = bytes[6];
    settings.aiProductionBonusPercent = bytes[7];
    settings.aiGoldBonusPercent       = bytes[8];
    settings.aiFoodBonusPercent       = bytes[9];
    settings.aiCultureBonusPercent    = bytes[10];
    settings.dominationMinimumTurns   = bytes[11];
    settings.combatSpeed              = bytes[12];
    settings.turnLimit                = bytes[21];
    settings.startingEra              = bytes[22];
    settings.multiplayerAiDifficulty  = bytes[23];
    settings.skipSpaceshipScenes      = bytes[24] != 0;
    settings.unitMovement             = bytes[25];
    settings.technologyCostMultiplier = bytes[26];
    for (unsigned index = 0; index < 4; ++index)
    {
        settings.gotwWeek |= uint32_t{ bytes[13 + index] } << (index * 8);
        settings.gotwSeed |= uint32_t{ bytes[17 + index] } << (index * 8);
    }
    if (settings.gotwCustomWeek ? (!gotw::IsValidWeek(settings.gotwWeek) || settings.gotwSeed != gotw::SeedForWeek(settings.gotwWeek))
                                : (settings.gotwWeek != 0 || settings.gotwSeed != 0))
    {
        return std::nullopt;
    }

    const size_t count  = bytes[3];
    size_t       offset = kHeaderSize;
    if (settings.rulesDigestPresent)
    {
        if (bytes.size() - offset < settings.rulesDigest.size())
        {
            return std::nullopt;
        }
        std::copy_n(bytes.begin() + offset, settings.rulesDigest.size(), settings.rulesDigest.begin());
        offset += settings.rulesDigest.size();
    }
    for (size_t index = 0; index < count; ++index)
    {
        ModRef mod;
        if (!readField(bytes, offset, mod.id) || !readField(bytes, offset, mod.version) ||
            !readField(bytes, offset, mod.displayName))
        {
            return std::nullopt;
        }
        if (mod.id.empty() || (!settings.mods.empty() && settings.mods.back().id >= mod.id) || offset >= bytes.size())
        {
            return std::nullopt;
        }
        mod.order = bytes[offset++];
        if (mod.order >= count || std::ranges::find(settings.mods, mod.order, &ModRef::order) != settings.mods.end())
        {
            return std::nullopt;
        }
        settings.mods.push_back(std::move(mod));
    }
    if (offset != bytes.size())
    {
        return std::nullopt;
    }
    return settings;
}

GameSnapshot ResolveForGame(bool networkGame, const rex::session_data::Status& status, const HostSettings& local)
{
    if (!networkGame)
    {
        return { SnapshotState::Local, Normalize(local, false), {} };
    }
    using State = rex::session_data::State;
    if (status.state == State::kPending)
    {
        return { SnapshotState::Pending, {}, "The host's game settings did not arrive in time" };
    }
    if (status.state != State::kHost && status.state != State::kReceived)
    {
        return { SnapshotState::Missing, {}, "The host's game settings are unavailable" };
    }
    if (!status.game_ready)
    {
        return { SnapshotState::Pending, {}, "This game's settings are not ready on the host's PC" };
    }
    const auto host = Decode(status.bytes);
    if (!host)
    {
        return { SnapshotState::Incompatible, {}, "The host's copy of the gameplay settings is missing, out of date or invalid" };
    }
    switch (CompareContent(*host, local))
    {
        case ContentMismatch::Mods:
            return { SnapshotState::Incompatible, {}, "The host's full set of mods does not match" };
        case ContentMismatch::Rules:
            return { SnapshotState::Incompatible, {}, "The host's rules differ or have not been checked" };
        case ContentMismatch::None:
            break;
    }
    return { status.state == State::kHost ? SnapshotState::Host : SnapshotState::Received, *host, {} };
}

ContentMismatch CompareContent(const HostSettings& host, const HostSettings& local)
{
    if (host.modsTruncated || local.modsTruncated || !DescribeModMismatch(host.mods, local.mods).empty())
    {
        return ContentMismatch::Mods;
    }
    if ((!host.mods.empty() || !local.mods.empty() || host.rulesDigestPresent || local.rulesDigestPresent) &&
        (!host.rulesDigestPresent || !local.rulesDigestPresent || host.rulesDigest != local.rulesDigest))
    {
        return ContentMismatch::Rules;
    }
    return ContentMismatch::None;
}

std::optional<LobbyWarning> CheckLobbyContent(const rex::session_data::Status& status, const HostSettings& local)
{
    if (status.state != rex::session_data::State::kReceived || status.game_ready)
    {
        return std::nullopt;
    }
    const auto host = Decode(status.bytes);
    if (host && CompareContent(*host, local) == ContentMismatch::None)
    {
        return std::nullopt;
    }
    if (host && !host->modsTruncated && !local.modsTruncated)
    {
        const std::string names = DescribeModMismatch(host->mods, local.mods);
        if (!names.empty())
        {
            return LobbyWarning{ "Mods differ from the host", names + ". Match the host's mods to play this game." };
        }
    }
    return LobbyWarning{ "Mods or rules differ", "Your mods or rules must match the host's before the game can start." };
}

std::string DescribeModMismatch(const std::vector<ModRef>& host, const std::vector<ModRef>& local, bool hostTruncated)
{
    std::vector<std::string> ids;
    for (const ModRef& mod : host)
    {
        ids.push_back(mod.id);
    }
    for (const ModRef& mod : local)
    {
        ids.push_back(mod.id);
    }
    std::ranges::sort(ids);
    const auto duplicates = std::ranges::unique(ids);
    ids.erase(duplicates.begin(), duplicates.end());

    std::vector<std::string> issues;
    for (const std::string& id : ids)
    {
        const ModRef* hostMod  = findMod(host, id);
        const ModRef* localMod = findMod(local, id);
        const char*   issue    = nullptr;
        if (localMod == nullptr)
        {
            issue = "host on, you off";
        }
        else if (hostMod == nullptr)
        {
            issue = hostTruncated ? nullptr : "host off, you on";
        }
        else if (hostMod->version != localMod->version)
        {
            issue = "different version";
        }
        if (issue != nullptr)
        {
            issues.push_back(shownName(localMod, hostMod, id) + ": " + issue);
        }
    }

    std::string text;
    for (size_t index = 0; index < issues.size() && index < kMaxListedIssues; ++index)
    {
        text += index == 0 ? "" : ". ";
        text += issues[index];
    }
    if (issues.size() > kMaxListedIssues)
    {
        text += ". " + std::to_string(issues.size() - kMaxListedIssues) + " more mods differ";
    }
    if (hostTruncated)
    {
        text += text.empty() ? "The host's full mod list could not be checked"
                             : ". The host's full mod list could not be checked";
    }
    return text;
}

MatchPlan PlanHostMatch(const HostSettings& host, const std::vector<InstalledMod>& installed, bool localNativeActive)
{
    if (host.modsTruncated)
    {
        return { {}, "The host's full mod list could not be checked" };
    }
    // Without the host's digest no loadout applied here can be confirmed, an empty one included.
    if (!host.rulesDigestPresent)
    {
        return { {}, "The host's mods can't be matched automatically" };
    }
    if (localNativeActive)
    {
        return { {}, "One of your mods needs a restart to turn off" };
    }

    std::vector<const ModRef*> ordered;
    for (const ModRef& mod : host.mods)
    {
        ordered.push_back(&mod);
    }
    std::ranges::stable_sort(ordered, {}, &ModRef::order);

    MatchPlan                plan;
    std::vector<std::string> issues;
    for (const ModRef* mod : ordered)
    {
        // A rejected folder can declare the same id as a good package; the good one wins.
        auto found = std::ranges::find_if(installed, [&](const InstalledMod& candidate)
                                          {
                                              return candidate.id == mod->id && candidate.usable;
                                          });
        if (found == installed.end())
        {
            found = std::ranges::find(installed, mod->id, &InstalledMod::id);
        }
        const std::string& name = !mod->displayName.empty() ? mod->displayName : mod->id;
        if (found == installed.end())
        {
            issues.push_back(name + ": not installed");
        }
        else if (found->version != mod->version)
        {
            issues.push_back(name + ": host has version " + mod->version + ", you have " + found->version);
        }
        else if (!found->usable)
        {
            issues.push_back(name + ": your copy can't be used");
        }
        else if (!found->lua)
        {
            issues.push_back(name + ": needs a restart to turn on");
        }
        else
        {
            plan.ids.push_back(mod->id);
        }
    }
    for (size_t index = 0; index < issues.size() && index < kMaxListedIssues; ++index)
    {
        plan.problem += index == 0 ? "" : ". ";
        plan.problem += issues[index];
    }
    if (issues.size() > kMaxListedIssues)
    {
        plan.problem += ". " + std::to_string(issues.size() - kMaxListedIssues) + " more mods can't be matched";
    }
    if (!plan.problem.empty())
    {
        plan.ids.clear();
    }
    return plan;
}

int32_t ResolveAiLimit(bool                             networkGame,
                       const rex::session_data::Status& status,
                       int32_t                          local,
                       std::string*                     source)
{
    const auto choose = [&](int32_t value, const char* from)
    {
        if (source != nullptr)
        {
            *source = from;
        }
        return value;
    };

    if (!networkGame)
    {
        return choose(std::clamp(local, int32_t{ 0 }, kMaxAiCivilizations), "local");
    }

    using State = rex::session_data::State;
    if (status.game_ready && (status.state == State::kHost || status.state == State::kReceived))
    {
        if (const auto settings = Decode(status.bytes))
        {
            return choose(settings->aiCivilizations, status.state == State::kHost ? "host" : "received");
        }
    }
    return choose(-1, "unavailable");
}

} // namespace rerevved::host_settings
