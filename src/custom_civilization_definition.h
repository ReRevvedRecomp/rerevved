#pragma once

// A custom civilization as data. The text only describes the bonuses; their
// effects are the Lua rules of the same package.

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rerevved::custom_civilization
{

constexpr std::string_view kContentKind        = "civilization";
constexpr std::string_view kIconFile           = "icon.dds";
constexpr std::string_view kLeaderFile         = "leader.dds";
constexpr std::string_view kLeaderLargeFile    = "leader_large.dds";
constexpr std::string_view kAchievementWinFile = "achievement_win.dds";
// The short greeting is optional; the first serves both without it.
constexpr std::string_view kMusicFile      = "music.mp3";
constexpr std::string_view kMusicShortFile = "music_short.mp3";

constexpr size_t kCityCount = 16;
constexpr size_t kEraCount  = 4;
// Guest buffer is 64 bytes.
constexpr size_t kNameLimit = 63;
// Guest text template is 128 bytes.
constexpr size_t kEraBonusLimit = 80;
constexpr size_t kLineLimit     = 120;
// The 3D leader figure's file stem, in lower-case letters, digits and underscores.
constexpr size_t kLeaderFigureLimit = 31;

constexpr uint32_t kSmallImageSide = 128;
// The selection screen draws the large portrait unscaled from y 3 to 351.
constexpr uint32_t kLargeImageHeight   = 348;
constexpr uint32_t kLargeImageMaxWidth = 512;
constexpr uint32_t kDdsHeaderSize      = 128;
constexpr size_t   kFileSizeLimit      = size_t{ 1 } << 20;
// Size of the largest retail greeting, FranceMusic.mp3 in Common0.FPK.
constexpr size_t kMusicSizeLimit = 71136;
static_assert(kMusicSizeLimit <= kFileSizeLimit);
constexpr size_t kVoiceStemLimit      = 31;
constexpr size_t kVoiceCodeLimit      = 15;
constexpr size_t kVoiceDirectoryLimit = 63;
constexpr size_t kVoiceCountLimit     = 20;

// A retail unit renamed for this civilization alone, as Rome's Knights are
// Cataphracts. `unitType` is the base UnitType.
struct UniqueUnit
{
    int32_t     unitType = -1;
    std::string name;
    std::string army;
};

// The base unit named by its retail English name, such as "Riflemen".
std::optional<int32_t> BaseUnitType(std::string_view name) noexcept;

struct VoiceClip
{
    uint32_t             code = 0;
    std::vector<uint8_t> bytes;
};

struct VoicePack
{
    std::string            stem;
    std::string            code;
    std::string            directory;
    std::vector<VoiceClip> clips;
};

struct Definition
{
    // "Canadians".
    std::string                         civilization;
    std::string                         leader;
    std::array<std::string, kCityCount> cities;
    // AARRGGBB with full alpha.
    uint32_t    colour = 0;
    std::string startingBonus;
    std::string specialUnits;
    // File stem of the 3D leader figure in a mod archive; empty keeps the stand-in.
    std::string               leaderFigure;
    std::optional<UniqueUnit> uniqueUnit;
    VoicePack                 voice;
    // Ancient, Medieval, Industrial, Modern.
    std::array<std::string, kEraCount> eraBonuses;
    bool                               winAchievementEnabled = false;
    // Whole DDS files; filled by LoadDefinition only.
    std::vector<uint8_t> icon;
    std::vector<uint8_t> leaderSmall;
    std::vector<uint8_t> leaderLarge;
    std::vector<uint8_t> achievementWin;
    std::vector<uint8_t> music;
    std::vector<uint8_t> musicShort;
};

// The short greeting falls back to the first.
std::span<const uint8_t> GreetingMusic(const Definition& definition, bool shortGreeting) noexcept;
std::span<const uint8_t> VoiceMusic(const Definition& definition, uint32_t code) noexcept;
bool                     VoiceConflicts(const Definition& first, const Definition& second);

// On failure `error` names the key at fault.
std::optional<Definition> ParseDefinition(std::string_view text, std::string& error);

struct ImageSize
{
    uint32_t width  = 0;
    uint32_t height = 0;
};

// Only an uncompressed A8R8G8B8 DDS holding exactly header plus pixels.
std::optional<ImageSize> DdsImageSize(std::span<const uint8_t> file) noexcept;

// Whole frames only, starting at a frame header, so an ID3 tag fails.
bool IsMpegLayer3(std::span<const uint8_t> file) noexcept;

std::optional<Definition> LoadDefinition(const std::filesystem::path& folder, std::string_view definitionFile, std::string& error);

// Slot i is civilization ID kFirstCustomCivilization + i.
constexpr int32_t kFirstCustomCivilization = 17;
constexpr size_t  kMaxCustomCivilizations  = 3;

struct Loaded
{
    std::string packageId;
    Definition  definition;
    std::string packageVersion;
};

// Peers share civilization IDs only when their fingerprints are equal.
using Fingerprint = std::array<uint8_t, 32>;

// SHA-256 over the loaded entries by position, so a failed load that shifts
// later IDs changes it. No entry gives the all-zero empty value.
Fingerprint MappingFingerprint(std::span<const Loaded> loaded);
bool        IsEmptyFingerprint(const Fingerprint& fingerprint) noexcept;

// A replaced set is kept alive: hooks may still hold pointers into it.
void SetLoaded(std::vector<Loaded> loaded);

Fingerprint LoadedFingerprint() noexcept;

const Definition* Find(int32_t civilization) noexcept;
size_t            LoadedCount() noexcept;
bool              HasMusic(int32_t civilization) noexcept;
bool              AnyMusic() noexcept;
bool              HasVoice(int32_t civilization) noexcept;
bool              AnyVoice() noexcept;
std::string_view  PackageId(int32_t civilization) noexcept;

} // namespace rerevved::custom_civilization
