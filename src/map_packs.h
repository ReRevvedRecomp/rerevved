#pragma once

#include <climits>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <filesystem>
#include <optional>

#include <rex/system/asset_overlay_catalog.h>

namespace rerevved::map_packs
{

// Packs live beside the executable (asset-pack.toml, assets/map-pack/dlc.fpk); map_order.txt orders them.
inline constexpr std::string_view kMapsDirectory   = "maps";
inline constexpr std::string_view kOrderFileName   = "map_order.txt";
inline constexpr std::string_view kPackDirectory   = "map-pack";
inline constexpr std::string_view kArchiveName     = "dlc.fpk";
inline constexpr size_t           kMaxArchiveBytes = 256u * 1024u * 1024u;

// Retail packs use scenario files 0-4 and scenario IDs below 100.
inline constexpr uint32_t kFirstPackSlot   = 5;
inline constexpr uint32_t kLastPackSlot    = 31;
inline constexpr int32_t  kFirstScenarioId = 100;

// Scenario files and IDs an archive may use, inclusive.
struct ArchiveRules
{
    uint32_t firstSlot         = kFirstPackSlot;
    uint32_t lastSlot          = kLastPackSlot;
    int32_t  firstScenarioId   = kFirstScenarioId;
    int32_t  lastScenarioId    = INT32_MAX;
    bool     requiresScenarios = true;
};

inline constexpr size_t kMaxScenarioFileBytes = 1024u * 1024u;

struct Scenario
{
    int32_t     id = 0;
    std::string map;
};

struct Contents
{
    std::vector<std::string> entryNames;
    std::vector<uint32_t>    slots;
    std::vector<Scenario>    scenarios;
};

using ReadAt = std::function<bool(uint64_t offset, std::span<uint8_t> out)>;

// Reads only the table and scenario files; returns why the archive is refused, or empty.
std::string ParseArchive(uint64_t size, const ReadAt& read, const ArchiveRules& rules, Contents& contents);

std::string ParseArchive(std::span<const uint8_t> archive, Contents& contents);

// Reads no entry data. Returns why the table is refused, or empty.
std::string ReadEntryNames(std::string_view label, uint64_t size, const ReadAt& read, std::vector<std::string>& names);

inline constexpr std::string_view kModContentDirectory = "content";

// Returns an empty string on success, otherwise why the mod archive is refused.
std::string ParseModArchive(std::span<const uint8_t> archive, Contents& contents);

struct ModContent
{
    std::string           id;
    std::filesystem::path root;
    bool                  active = false; // the mod's Lua was accepted
};

struct ActiveMods
{
    std::vector<ModContent>  active;
    std::vector<std::string> skipped;
};

ActiveMods SelectActiveMods(std::span<const ModContent> mods);

struct Candidate
{
    std::string id;
    Contents    contents;
};

struct Decision
{
    std::string id;
    bool        accepted = false;
    std::string reason;
};

// A pack repeating an earlier accepted pack's archive entries, MAP names or scenario IDs is refused.
std::vector<Decision> SelectPacks(std::span<const Candidate> candidates);

struct RetailNames
{
    std::set<std::string> names;      // lowercase
    std::set<uint32_t>    hashes;     // LookupHash of each name
    std::string           unreadable; // why the base archive names are unknown; empty when complete
};

// The guest's archive lookup hash: ASCII-folded name, reflected CRC-32 seeded with 0xFFFFFFFF, no final XOR.
uint32_t LookupHash(std::string_view name);

void AddRetailNames(RetailNames& retail, std::span<const std::string> entryNames);

// All are refused when the retail names are unreadable.
std::vector<Decision> SelectModArchives(std::span<const Candidate> earlier, std::span<const Candidate> mods, const RetailNames& retail);

// XContent file names hold at most 42 characters.
inline constexpr size_t kMaxContentName = 42;

std::string ContentName(std::string_view packId);

// Empty when the mod ID cannot name content.
std::string ModContentName(std::string_view modId);

// Empty when the assets folder holds only map-pack/dlc.fpk, otherwise why it is refused.
std::string CheckPackFiles(const std::filesystem::path& assetsRoot);

// Problems are logged; an invalid order file enables none.
std::vector<rex::system::AssetOverlayPackage> SelectEnabled(
    const std::filesystem::path& profileRoot, const std::filesystem::path& mapsRoot);

const std::vector<std::string>& StartupOrder();

// Must run before the guest main thread starts; refused packs are logged by package ID.
void RegisterSelected(std::span<const rex::system::AssetOverlayPackage> packages);

// True when a mod archive registered at startup holds this entry. Names compare without case.
bool IsModContentEntry(std::string_view name);

// Must run before the guest main thread starts, after RegisterSelected and the mods' script dispatch.
void RegisterModArchives(std::span<const ModContent> mods, const std::filesystem::path& gameDataRoot, std::span<const std::string> retailDlcNames);

struct ScenarioOwner
{
    int32_t     id = 0;
    std::string pack;
    std::string map;
};

// The registered pack that supplied this scenario ID, or null.
const ScenarioOwner* FindScenarioOwner(int32_t scenarioId);

// A save header is twelve comma-separated numbers ending in the scenario ID (-1 for a standard game).
inline constexpr size_t kSaveHeaderFields = 12;

// The scenario ID of a save header line, or nullopt when the line is not a save header.
std::optional<int32_t> SaveScenarioId(std::string_view header);

// Required-content bits 0-2 name the retail Wonder packs; higher bits name the scenario's source pack.
inline constexpr uint32_t kSaveWonderPackBits = 0x7;

} // namespace rerevved::map_packs
