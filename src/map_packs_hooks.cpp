// Serve map packs as title-owned marketplace content so scans rescan scenarios without announcing a retail pack.

#include "game_content.h"
#include "map_packs.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <rex/filesystem.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/asset_overlay_loadout.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xam/content_manager.h>

REX_EXTERN(__imp__sub_82E2C890);
REX_EXTERN(__imp__sub_82E29570);
REX_EXTERN(__imp__sub_82E2A5F0);
REX_EXTERN(__imp__sub_82CC29B8);

namespace
{

namespace map_packs = rerevved::map_packs;
using rex::X_RESULT;

// Retail bits stop at 0x100 and zero masks skip rescan; this title-only bit forces rescan, hidden from DLC popup and multiplayer checks.
constexpr uint32_t kMapPackScanBit   = 0x80000000u;
constexpr uint32_t kScanOwnerMaskOff = 8;

// Parsed save header record: text pointer (length at pointer - 4) and required-content mask.
constexpr uint32_t kSaveHeaderTextOff = 4;
constexpr uint32_t kSaveHeaderMaskOff = 24;
constexpr uint32_t kMaxSaveHeaderText = 128;

std::atomic<bool> mapPacksRegistered{ false };
std::atomic<bool> saveMaskLogged{ false };
// Set for the rescan owner's own scan call only; nested owners save and restore it.
thread_local bool scanBitPending = false;

bool readArchive(const std::filesystem::path& path, std::vector<uint8_t>& bytes)
{
    std::error_code ec;
    const auto      size = std::filesystem::file_size(path, ec);
    if (ec || size > map_packs::kMaxArchiveBytes)
    {
        return false;
    }
    bytes.resize(static_cast<size_t>(size));
    std::ifstream in(path, std::ios::binary);
    return in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))
        .good();
}

void stripScanBit(uint8_t* base, uint32_t owner)
{
    auto* mask = base + owner + kScanOwnerMaskOff;
    rex::memory::store_and_swap<uint32_t>(
        mask, rex::memory::load_and_swap<uint32_t>(mask) & ~kMapPackScanBit);
}

} // namespace

std::vector<rex::system::AssetOverlayPackage> rerevved::map_packs::SelectEnabled(
    const std::filesystem::path& profileRoot, const std::filesystem::path& mapsRoot)
{
    const auto catalog   = rex::system::DiscoverAssetOverlayCatalog(mapsRoot);
    const auto order     = rex::system::ReadAssetOverlayLoadout(profileRoot, {}, kOrderFileName);
    auto       selection = rex::system::SelectAssetOverlayLoadout(catalog, order);
    if (!selection.IsValid())
    {
        for (const auto& diagnostic : selection.diagnostics)
        {
            REXLOG_ERROR("Map pack selection: {}", diagnostic.message);
        }
        return {};
    }
    return std::move(selection.packages);
}

namespace
{

std::vector<std::string>                        startupOrder;
std::vector<rerevved::map_packs::ScenarioOwner> scenarioOwners;
// Packs that registered, so a later mod archive cannot repeat one of their entries.
std::vector<rerevved::map_packs::Candidate> registeredPacks;
// Written once before the guest main thread starts, then only read.
std::set<std::string> modContentEntries;

std::string lowerName(std::string_view name)
{
    std::string result(name);
    std::ranges::transform(result, result.begin(), [](unsigned char ch)
                           {
                               return static_cast<char>(std::tolower(ch));
                           });
    return result;
}

std::string displayName(const std::filesystem::path& path)
{
    try
    {
        return rex::path_to_utf8(path.filename());
    }
    catch (const std::exception&)
    {
        return "an archive with a name that is not valid Unicode";
    }
}

bool isFpk(const std::filesystem::path& path)
{
    constexpr std::string_view kExtension = ".fpk";
    return std::ranges::equal(path.extension().native(), kExtension, [](auto actual, char expected)
                              {
                                  return actual < 0x80 && std::tolower(static_cast<unsigned char>(actual)) == expected;
                              });
}

// Entry names of every base archive, read from the tables only, so a mod archive cannot shadow one.
map_packs::RetailNames readBaseNames(const std::filesystem::path& gameDataRoot)
{
    map_packs::RetailNames             retail;
    const auto                         folder = gameDataRoot / "Resource" / "Common";
    std::vector<std::filesystem::path> archives;
    std::error_code                    ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code statusError;
        const bool      regular = it->is_regular_file(statusError);
        if (statusError && isFpk(it->path()))
        {
            retail.unreadable = fmt::format("{} cannot be inspected", displayName(it->path()));
            return retail;
        }
        if (regular && isFpk(it->path()))
        {
            archives.push_back(it->path());
        }
    }
    if (ec)
    {
        retail.unreadable = fmt::format("Resource/Common is unreadable: {}", ec.message());
        return retail;
    }
    if (archives.empty())
    {
        retail.unreadable = "Resource/Common holds no .FPK archive";
        return retail;
    }
    for (const auto& archive : archives)
    {
        const auto    size = std::filesystem::file_size(archive, ec);
        std::ifstream in(archive, std::ios::binary);
        if (ec || !in)
        {
            retail.unreadable = fmt::format("{} cannot be opened", displayName(archive));
            return retail;
        }
        const map_packs::ReadAt read = [&in](uint64_t offset, std::span<uint8_t> out)
        {
            in.clear();
            in.seekg(static_cast<std::streamoff>(offset));
            return in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size())).good();
        };
        std::vector<std::string> names;
        if (auto error = map_packs::ReadEntryNames(displayName(archive), size, read, names); !error.empty())
        {
            retail.unreadable = std::move(error);
            return retail;
        }
        map_packs::AddRetailNames(retail, names);
    }
    return retail;
}

} // namespace

const rerevved::map_packs::ScenarioOwner* rerevved::map_packs::FindScenarioOwner(int32_t scenarioId)
{
    for (const auto& owner : scenarioOwners)
    {
        if (owner.id == scenarioId)
        {
            return &owner;
        }
    }
    return nullptr;
}

const std::vector<std::string>& rerevved::map_packs::StartupOrder()
{
    return startupOrder;
}

bool rerevved::map_packs::IsModContentEntry(std::string_view name)
{
    return modContentEntries.contains(lowerName(name));
}

void rerevved::map_packs::RegisterSelected(std::span<const rex::system::AssetOverlayPackage> packages)
{
    startupOrder.clear();
    scenarioOwners.clear();
    registeredPacks.clear();
    for (const auto& package : packages)
        startupOrder.push_back(package.id);
    std::vector<Candidate>             candidates;
    std::vector<std::filesystem::path> roots;
    std::vector<std::string>           names;
    for (const auto& package : packages)
    {
        const auto root    = package.assets_root / kPackDirectory;
        const auto archive = root / kArchiveName;
        if (auto error = CheckPackFiles(package.assets_root); !error.empty())
        {
            REXLOG_ERROR("Map pack '{}' refused: {}", package.id, error);
            continue;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(archive, ec))
        {
            REXLOG_ERROR("Map pack '{}' refused: assets/map-pack/dlc.fpk is missing", package.id);
            continue;
        }
        std::vector<uint8_t> bytes;
        if (!readArchive(archive, bytes))
        {
            REXLOG_ERROR("Map pack '{}' refused: dlc.fpk is unreadable or larger than {} bytes",
                         package.id,
                         kMaxArchiveBytes);
            continue;
        }
        if (ContentName(package.id).empty())
        {
            REXLOG_ERROR("Map pack '{}' refused: package ID cannot name content", package.id);
            continue;
        }
        Candidate candidate{ package.id, {} };
        if (auto error = ParseArchive(bytes, candidate.contents); !error.empty())
        {
            REXLOG_ERROR("Map pack '{}' refused: {}", package.id, error);
            continue;
        }
        candidates.push_back(std::move(candidate));
        roots.push_back(root);
        names.push_back(ContentName(package.id));
    }
    if (candidates.empty())
    {
        return;
    }

    auto*      content   = REX_KERNEL_STATE()->content_manager();
    const auto decisions = SelectPacks(candidates);
    for (size_t index = 0; index < decisions.size(); ++index)
    {
        const auto& decision = decisions[index];
        if (!decision.accepted)
        {
            REXLOG_ERROR("Map pack '{}' refused: {}", decision.id, decision.reason);
            continue;
        }
        const auto result = content->AddTitlePackage(rerevved::kTitleId, names[index], roots[index]);
        if (result != X_ERROR_SUCCESS)
        {
            REXLOG_ERROR("Map pack '{}' refused: content registration failed ({:08X})",
                         decision.id,
                         result);
            continue;
        }
        // A mod archive takes the map pack scan too: that is the route observed to mount an archive.
        mapPacksRegistered.store(true);
        for (const auto& scenario : candidates[index].contents.scenarios)
        {
            scenarioOwners.push_back({ scenario.id, decision.id, scenario.map });
        }
        REXLOG_INFO("Map pack '{}' registered with {} scenario(s)", decision.id, candidates[index].contents.scenarios.size());
        registeredPacks.push_back(std::move(candidates[index]));
    }
}

void rerevved::map_packs::RegisterModArchives(
    std::span<const ModContent>  mods,
    const std::filesystem::path& gameDataRoot,
    std::span<const std::string> retailDlcNames)
{
    modContentEntries.clear();
    const auto selected = SelectActiveMods(mods);
    for (const auto& id : selected.skipped)
    {
        REXLOG_WARN("Mod archive '{}' skipped: the mod is not active", id);
    }
    if (selected.active.empty())
    {
        return;
    }

    auto retail = readBaseNames(gameDataRoot);
    AddRetailNames(retail, retailDlcNames);
    std::vector<Candidate>             candidates;
    std::vector<std::filesystem::path> roots;
    std::vector<std::string>           names;
    for (const auto& mod : selected.active)
    {
        std::vector<uint8_t> bytes;
        if (!readArchive(mod.root / kArchiveName, bytes))
        {
            REXLOG_ERROR("Mod '{}' archive refused: content/dlc.fpk is unreadable or larger than {} bytes",
                         mod.id,
                         kMaxArchiveBytes);
            continue;
        }
        if (ModContentName(mod.id).empty())
        {
            REXLOG_ERROR("Mod '{}' archive refused: package ID cannot name content", mod.id);
            continue;
        }
        Candidate candidate{ mod.id, {} };
        if (auto error = ParseModArchive(bytes, candidate.contents); !error.empty())
        {
            REXLOG_ERROR("Mod '{}' archive refused: {}", mod.id, error);
            continue;
        }
        candidates.push_back(std::move(candidate));
        roots.push_back(mod.root);
        names.push_back(ModContentName(mod.id));
    }
    if (candidates.empty())
    {
        return;
    }

    auto*      content   = REX_KERNEL_STATE()->content_manager();
    const auto decisions = SelectModArchives(registeredPacks, candidates, retail);
    for (size_t index = 0; index < decisions.size(); ++index)
    {
        const auto& decision = decisions[index];
        if (!decision.accepted)
        {
            REXLOG_ERROR("Mod archive '{}' refused: {}", decision.id, decision.reason);
            continue;
        }
        const auto result = content->AddTitlePackage(rerevved::kTitleId, names[index], roots[index]);
        if (result != X_ERROR_SUCCESS)
        {
            REXLOG_ERROR("Mod archive '{}' refused: content registration failed ({:08X})",
                         decision.id,
                         result);
            continue;
        }
        // A mod archive takes the map pack scan too: that is the route observed to mount an archive.
        mapPacksRegistered.store(true);
        for (const auto& name : candidates[index].contents.entryNames)
        {
            modContentEntries.insert(lowerName(name));
        }
        REXLOG_INFO("Mod archive '{}' registered with {} file(s)", decision.id, candidates[index].contents.entryNames.size());
    }
}

REX_HOOK_RAW(sub_82E2C890)
{
    const uint32_t owner = ctx.r3.u32;
    const bool     outer = scanBitPending;
    stripScanBit(base, owner);
    scanBitPending = mapPacksRegistered.load();
    __imp__sub_82E2C890(ctx, base);
    scanBitPending = outer;
    stripScanBit(base, owner);
}

REX_HOOK_RAW(sub_82E29570)
{
    const bool addBit = std::exchange(scanBitPending, false);
    __imp__sub_82E29570(ctx, base);
    if (addBit)
    {
        ctx.r3.u64 = ctx.r3.u32 | kMapPackScanBit;
    }
}

REX_HOOK_RAW(sub_82E2A5F0)
{
    __imp__sub_82E2A5F0(ctx, base);
    ctx.r3.u64 = ctx.r3.u32 & ~kMapPackScanBit;
}

// A save on a pack scenario records a scenario pack bit that no installed content supplies, so the Load list refuses it.
REX_HOOK_RAW(sub_82CC29B8)
{
    const uint32_t record = ctx.r6.u32;
    __imp__sub_82CC29B8(ctx, base);
    if (!record || !ctx.r3.u32)
    {
        return;
    }
    auto*          maskAt = base + record + kSaveHeaderMaskOff;
    const uint32_t mask   = rex::memory::load_and_swap<uint32_t>(maskAt);
    const uint32_t text   = rex::memory::load_and_swap<uint32_t>(base + record + kSaveHeaderTextOff);
    if (!(mask & ~map_packs::kSaveWonderPackBits) || text < 4)
    {
        return;
    }
    const uint32_t length = rex::memory::load_and_swap<uint32_t>(base + text - 4);
    if (!length || length > kMaxSaveHeaderText)
    {
        return;
    }
    const auto  scenario = map_packs::SaveScenarioId({ reinterpret_cast<const char*>(base + text), length });
    const auto* owner    = scenario ? map_packs::FindScenarioOwner(*scenario) : nullptr;
    if (!owner)
    {
        return;
    }
    rex::memory::store_and_swap<uint32_t>(maskAt, mask & map_packs::kSaveWonderPackBits);
    if (!saveMaskLogged.exchange(true))
    {
        REXLOG_DEBUG("Map pack '{}' supplies scenario {}: save content mask {:08X} accepted", owner->pack, *scenario, mask);
    }
}
