#include "custom_civilization_definition.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <rex/crypto/sha256.h>
#include <toml++/toml.hpp>

namespace rerevved::custom_civilization
{

namespace
{

// Printable ASCII without the characters that open a token in guest text.
bool plainText(std::string_view text) noexcept
{
    return std::all_of(text.begin(), text.end(), [](char c)
                       {
                           return c >= 0x20 && c <= 0x7E && c != '@' && c != '%';
                       });
}

bool readText(const toml::table& table, std::string_view key, size_t limit, bool required, std::string& out, std::string& error)
{
    const auto value = table[key].value<std::string>();
    if (!value)
    {
        if (table.contains(key) || required)
        {
            error = std::string(key) + ": expected a string";
            return false;
        }
        out.clear();
        return true;
    }
    if ((required && value->empty()) || value->size() > limit || !plainText(*value))
    {
        error = std::string(key) + ": expected " + (required ? "1" : "0") + " to " + std::to_string(limit) + " printable ASCII characters without @ or %";
        return false;
    }
    out = *value;
    return true;
}

bool readLeaderFigure(const toml::table& table, std::string& out, std::string& error)
{
    out.clear();
    if (!table.contains("leader_figure"))
    {
        return true;
    }
    const auto value = table["leader_figure"].value<std::string>();
    if (!value || value->empty() || value->size() > kLeaderFigureLimit ||
        !std::all_of(value->begin(), value->end(), [](char c)
                     {
                         return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
                     }))
    {
        error = "leader_figure: expected 1 to " + std::to_string(kLeaderFigureLimit) + " lower-case letters, digits or underscores";
        return false;
    }
    out = *value;
    return true;
}

bool readVoice(const toml::table& table, VoicePack& out, std::string& error)
{
    out = {};
    if (!table.contains("voice"))
    {
        return true;
    }
    const toml::table* voice = table["voice"].as_table();
    if (!voice)
    {
        error = "voice: expected a table";
        return false;
    }
    const auto stem = (*voice)["stem"].value<std::string>();
    if (!stem || stem->empty() || stem->size() > kVoiceStemLimit ||
        !std::all_of(stem->begin(), stem->end(), [](char c)
                     {
                         return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
                     }))
    {
        error = "voice.stem: expected 1 to " + std::to_string(kVoiceStemLimit) + " lower-case letters, digits or underscores";
        return false;
    }
    const auto code = (*voice)["code"].value<std::string>();
    if (!code || code->empty() || code->size() > kVoiceCodeLimit ||
        !std::all_of(code->begin(), code->end(), [](char c)
                     {
                         return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
                     }))
    {
        error = "voice.code: expected 1 to " + std::to_string(kVoiceCodeLimit) + " upper-case letters or digits";
        return false;
    }
    const auto directory = voice->contains("directory") ? (*voice)["directory"].value<std::string>() : std::optional<std::string>("voice");
    if (!directory || directory->empty() || directory->size() > kVoiceDirectoryLimit || directory->front() == '/' || directory->back() == '/' ||
        directory->find('\\') != std::string::npos ||
        !std::all_of(directory->begin(), directory->end(), [](char c)
                     {
                         return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '/';
                     }))
    {
        error = "voice.directory: expected a safe relative lower-case path";
        return false;
    }
    for (size_t at = 0; at < directory->size();)
    {
        const size_t end = directory->find('/', at);
        if (end == at || directory->substr(at, end == std::string::npos ? end : end - at) == "." ||
            directory->substr(at, end == std::string::npos ? end : end - at) == "..")
        {
            error = "voice.directory: expected a safe relative lower-case path";
            return false;
        }
        if (end == std::string::npos)
        {
            break;
        }
        at = end + 1;
    }
    const toml::array* entries = (*voice)["entries"].as_array();
    if (!entries || entries->empty() || entries->size() > kVoiceCountLimit)
    {
        error = "voice.entries: expected 1 to " + std::to_string(kVoiceCountLimit) + " positive numbers";
        return false;
    }
    out.stem      = *stem;
    out.code      = *code;
    out.directory = *directory;
    for (const auto& entry : *entries)
    {
        const auto value = entry.value<int64_t>();
        if (!value || *value <= 0 || *value > 9999 || std::ranges::any_of(out.clips, [value](const VoiceClip& clip)
                                                                          {
                                                                              return clip.code == static_cast<uint32_t>(*value);
                                                                          }))
        {
            error = "voice.entries: expected distinct positive numbers up to 9999";
            return false;
        }
        out.clips.push_back({ static_cast<uint32_t>(*value), {} });
    }
    return true;
}

bool readAchievementOptIn(const toml::table& table, bool& out, std::string& error)
{
    out = false;
    if (!table.contains("achievements"))
    {
        return true;
    }
    const toml::table* achievements = table["achievements"].as_table();
    const auto         win          = achievements ? (*achievements)["win"].value<std::string>() : std::nullopt;
    if (!achievements || !win || *win != kAchievementWinFile)
    {
        error = "achievements.win: expected \"" + std::string(kAchievementWinFile) + "\"";
        return false;
    }
    out = true;
    return true;
}

// Base UnitTypes the unit name selector maps, by their retail English names.
constexpr std::array<std::pair<std::string_view, int32_t>, 20> kBaseUnits = { {
    { "Warrior", 6 },
    { "Militia", 7 },
    { "Legion", 8 },
    { "Archer", 9 },
    { "Riflemen", 10 },
    { "Modern Infantry", 11 },
    { "Horsemen", 12 },
    { "Knights", 13 },
    { "Tank", 14 },
    { "Pikemen", 15 },
    { "Catapult", 16 },
    { "Cannon", 17 },
    { "Artillery", 18 },
    { "Submarine", 19 },
    { "Galley", 20 },
    { "Galleon", 21 },
    { "Cruiser", 22 },
    { "Battleship", 23 },
    { "Bomber", 25 },
    { "Fighter", 26 },
} };

bool readUniqueUnit(const toml::table& table, std::optional<UniqueUnit>& out, std::string& error)
{
    out.reset();
    if (!table.contains("unique_unit"))
    {
        return true;
    }
    const toml::table* unit = table["unique_unit"].as_table();
    if (!unit)
    {
        error = "unique_unit: expected a table";
        return false;
    }
    UniqueUnit result;
    const auto base = (*unit)["base"].value<std::string>();
    const auto type = base ? BaseUnitType(*base) : std::nullopt;
    if (!type)
    {
        error = "unique_unit.base: expected the English name of a retail base unit, such as \"Riflemen\"";
        return false;
    }
    result.unitType = *type;
    if (!readText(*unit, "name", kNameLimit, true, result.name, error) || !readText(*unit, "army", kNameLimit, true, result.army, error))
    {
        error = "unique_unit." + error;
        return false;
    }
    out = std::move(result);
    return true;
}

bool readColour(const toml::table& table, uint32_t& out, std::string& error)
{
    const auto value = table["colour"].value<std::string>();
    if (!value || value->size() != 7 || (*value)[0] != '#')
    {
        error = "colour: expected \"#RRGGBB\"";
        return false;
    }
    uint32_t colour = 0;
    for (size_t i = 1; i < value->size(); ++i)
    {
        const char c     = (*value)[i];
        const int  digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                        : c >= 'A' && c <= 'F'   ? c - 'A' + 10
                                                                                 : -1;
        if (digit < 0)
        {
            error = "colour: expected \"#RRGGBB\"";
            return false;
        }
        colour = colour << 4 | static_cast<uint32_t>(digit);
    }
    out = 0xFF000000u | colour;
    return true;
}

uint32_t readU32(std::span<const uint8_t> file, size_t at) noexcept
{
    return uint32_t{ file[at] } | uint32_t{ file[at + 1] } << 8 | uint32_t{ file[at + 2] } << 16 | uint32_t{ file[at + 3] } << 24;
}

bool readFile(const std::filesystem::path& path, std::vector<uint8_t>& out)
{
    std::error_code failure;
    const auto      size = std::filesystem::file_size(path, failure);
    std::ifstream   file(path, std::ios::binary);
    if (failure || size > kFileSizeLimit || !file)
    {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return out.size() <= kFileSizeLimit;
}

bool readImage(const std::filesystem::path& folder, std::string_view name, bool large, std::vector<uint8_t>& out, std::string& error)
{
    if (!readFile(folder / name, out))
    {
        error = std::string(name) + ": cannot read the file, or it is over " + std::to_string(kFileSizeLimit) + " bytes";
        return false;
    }
    const auto size = DdsImageSize(out);
    if (!size)
    {
        error = std::string(name) + ": expected an uncompressed 32-bit A8R8G8B8 DDS file with nothing after its pixels";
        return false;
    }
    const bool fits = large ? size->height == kLargeImageHeight && size->width <= kLargeImageMaxWidth
                            : size->width == kSmallImageSide && size->height == kSmallImageSide;
    if (!fits)
    {
        error = std::string(name) + ": is " + std::to_string(size->width) + " by " + std::to_string(size->height) + ", expected " +
                (large ? "a height of " + std::to_string(kLargeImageHeight) + " and a width up to " + std::to_string(kLargeImageMaxWidth)
                       : std::to_string(kSmallImageSide) + " by " + std::to_string(kSmallImageSide));
        return false;
    }
    return true;
}

bool readMusic(const std::filesystem::path& folder, std::string_view name, std::vector<uint8_t>& out, bool& present, std::string& error)
{
    const auto        path = folder / name;
    std::error_code   failure;
    const std::string label(name);
    const auto        status = std::filesystem::status(path, failure);
    if (status.type() == std::filesystem::file_type::not_found)
    {
        present = false;
        return true;
    }
    if (failure)
    {
        error = label + ": cannot check the file: " + failure.message();
        return false;
    }
    present = status.type() == std::filesystem::file_type::regular;
    if (!present)
    {
        return true;
    }
    const auto size = std::filesystem::file_size(path, failure);
    if (failure)
    {
        error = label + ": cannot read the file";
        return false;
    }
    if (size == 0 || size > kMusicSizeLimit)
    {
        error = label + ": is " + std::to_string(size) + " bytes, expected 1 to " + std::to_string(kMusicSizeLimit);
        return false;
    }
    std::ifstream file(path, std::ios::binary);
    out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    if (out.size() != size)
    {
        error = label + ": cannot read the file";
        return false;
    }
    if (!IsMpegLayer3(out))
    {
        error = label + ": is not whole MPEG audio Layer 3 frames with no ID3 tag or other data";
        return false;
    }
    return true;
}

bool isPlainVoicePath(const std::filesystem::path& root, const std::filesystem::path& path, bool directory)
{
    const auto plainStatus = [](const std::filesystem::path& candidate, std::error_code& error)
    {
        const auto status = std::filesystem::symlink_status(candidate, error);
        if (error || status.type() == std::filesystem::file_type::symlink)
        {
            return false;
        }
#if defined(_WIN32)
        const DWORD attributes = GetFileAttributesW(candidate.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        {
            return false;
        }
#endif
        return true;
    };

    std::error_code error;
    if (!plainStatus(root, error) || !std::filesystem::is_directory(std::filesystem::symlink_status(root, error)))
    {
        return false;
    }
    const auto relative = path.lexically_relative(root);
    if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
    {
        return false;
    }
    std::filesystem::path current = root;
    for (auto component = relative.begin(); component != relative.end(); ++component)
    {
        current /= *component;
        if (!plainStatus(current, error))
        {
            return false;
        }
        const bool last   = std::next(component) == relative.end();
        const auto status = std::filesystem::symlink_status(current, error);
        if (error || (last ? (directory ? !std::filesystem::is_directory(status) : !std::filesystem::is_regular_file(status))
                           : !std::filesystem::is_directory(status)))
        {
            return false;
        }
    }
    return true;
}

bool readVoiceFiles(const std::filesystem::path& folder, VoicePack& voice, std::string& error)
{
    if (voice.clips.empty())
    {
        return true;
    }
    const auto voiceDirectory = folder / voice.directory;
    if (!isPlainVoicePath(folder, voiceDirectory, true))
    {
        error = voice.directory + ": expected a plain directory in the package";
        return false;
    }
    for (VoiceClip& clip : voice.clips)
    {
        const std::string name = voice.stem + std::to_string(clip.code) + ".mp3";
        const auto        path = voiceDirectory / name;
        if (!isPlainVoicePath(folder, path, false))
        {
            error = voice.directory + "/" + name + ": expected a plain file in the package";
            return false;
        }
        std::error_code failure;
        const auto      size = std::filesystem::file_size(path, failure);
        std::ifstream   file(path, std::ios::binary);
        if (failure || size == 0 || size > kMusicSizeLimit || !file)
        {
            error = voice.directory + "/" + name + ": cannot read the file, or it is over " + std::to_string(kMusicSizeLimit) + " bytes";
            return false;
        }
        clip.bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        if (clip.bytes.size() != size || !IsMpegLayer3(clip.bytes))
        {
            error = voice.directory + "/" + name + ": is not whole MPEG audio Layer 3 frames with no ID3 tag or other data";
            return false;
        }
    }
    return true;
}

struct LoadedSet
{
    std::vector<Loaded> items;
    Fingerprint         fingerprint{};
};

std::atomic<const LoadedSet*> g_loaded{ nullptr };

const Loaded* findLoaded(int32_t civilization) noexcept
{
    const LoadedSet* set   = g_loaded.load(std::memory_order_acquire);
    const int64_t    index = int64_t{ civilization } - kFirstCustomCivilization;
    return set && index >= 0 && index < static_cast<int64_t>(set->items.size()) ? &set->items[static_cast<size_t>(index)] : nullptr;
}

} // namespace

std::optional<int32_t> BaseUnitType(std::string_view name) noexcept
{
    for (const auto& [unit, type] : kBaseUnits)
    {
        if (unit == name)
        {
            return type;
        }
    }
    return std::nullopt;
}

std::optional<Definition> ParseDefinition(std::string_view text, std::string& error)
{
    toml::table table;
    try
    {
        table = toml::parse(text);
    }
    catch (const toml::parse_error& failure)
    {
        error = std::string("not valid TOML: ") + std::string(failure.description());
        return std::nullopt;
    }
    Definition definition;
    if (!readText(table, "civilization", kNameLimit, true, definition.civilization, error) ||
        !readText(table, "leader", kNameLimit, true, definition.leader, error) ||
        !readColour(table, definition.colour, error) ||
        !readText(table, "starting_bonus", kLineLimit, false, definition.startingBonus, error) ||
        !readText(table, "special_units", kLineLimit, false, definition.specialUnits, error) ||
        !readLeaderFigure(table, definition.leaderFigure, error) ||
        !readAchievementOptIn(table, definition.winAchievementEnabled, error) ||
        !readUniqueUnit(table, definition.uniqueUnit, error) ||
        !readVoice(table, definition.voice, error))
    {
        return std::nullopt;
    }
    const toml::array* cities = table["cities"].as_array();
    if (!cities || cities->size() != kCityCount)
    {
        error = "cities: expected " + std::to_string(kCityCount) + " names";
        return std::nullopt;
    }
    for (size_t i = 0; i < kCityCount; ++i)
    {
        const auto city = (*cities)[i].value<std::string>();
        if (!city || city->empty() || city->size() > kNameLimit || !plainText(*city))
        {
            error = "cities: entry " + std::to_string(i + 1) + " is not a name of 1 to " + std::to_string(kNameLimit) + " printable ASCII characters";
            return std::nullopt;
        }
        definition.cities[i] = *city;
    }
    const toml::table* eras = table["era_bonuses"].as_table();
    if (!eras)
    {
        error = "era_bonuses: expected a table";
        return std::nullopt;
    }
    static constexpr std::array<std::string_view, kEraCount> kEraKeys = { "ancient", "medieval", "industrial", "modern" };
    for (size_t i = 0; i < kEraCount; ++i)
    {
        if (!readText(*eras, kEraKeys[i], kEraBonusLimit, true, definition.eraBonuses[i], error))
        {
            error = "era_bonuses." + error;
            return std::nullopt;
        }
    }
    return definition;
}

std::optional<ImageSize> DdsImageSize(std::span<const uint8_t> file) noexcept
{
    // Header words after the magic: size 124 at 4, height at 12, width at 16;
    // pixel format size 32 at 76, flags at 80, bit count at 88, then the four
    // channel masks.
    constexpr uint32_t kRgbWithAlpha = 0x41;
    if (file.size() < kDdsHeaderSize || std::memcmp(file.data(), "DDS ", 4) != 0 || readU32(file, 4) != 124 ||
        readU32(file, 76) != 32 || (readU32(file, 80) & kRgbWithAlpha) != kRgbWithAlpha || readU32(file, 88) != 32 || readU32(file, 92) != 0x00FF0000 ||
        readU32(file, 96) != 0x0000FF00 || readU32(file, 100) != 0x000000FF || readU32(file, 104) != 0xFF000000)
    {
        return std::nullopt;
    }
    const ImageSize size{ readU32(file, 16), readU32(file, 12) };
    if (size.width == 0 || size.height == 0 || size.width > 4096 || size.height > 4096 ||
        file.size() - kDdsHeaderSize != size_t{ size.width } * size.height * 4)
    {
        return std::nullopt;
    }
    return size;
}

bool IsMpegLayer3(std::span<const uint8_t> file) noexcept
{
    // Index 0 is free format: no computable frame length.
    static constexpr std::array<uint16_t, 16> kBitrateV1 = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
    static constexpr std::array<uint16_t, 16> kBitrateV2 = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
    static constexpr std::array<uint16_t, 3>  kRateV1    = { 44100, 48000, 32000 };

    if (file.empty())
    {
        return false;
    }
    for (size_t at = 0; at < file.size();)
    {
        if (file.size() - at < 4)
        {
            return false;
        }
        const uint8_t version = file[at + 1] >> 3 & 3;
        const uint8_t layer   = file[at + 1] >> 1 & 3;
        const uint8_t bitrate = file[at + 2] >> 4;
        const uint8_t rate    = file[at + 2] >> 2 & 3;
        if (file[at] != 0xFF || (file[at + 1] & 0xE0) != 0xE0 || version == 1 || layer != 1 || bitrate == 0 || bitrate == 15 || rate == 3)
        {
            return false;
        }
        const bool     mpeg1       = version == 3;
        const uint32_t kbit        = mpeg1 ? kBitrateV1[bitrate] : kBitrateV2[bitrate];
        const uint32_t sampleRate  = kRateV1[rate] >> (mpeg1 ? 0 : version == 2 ? 1
                                                                                : 2);
        const uint32_t padding     = file[at + 2] >> 1 & 1;
        const size_t   frameLength = (mpeg1 ? 144u : 72u) * kbit * 1000u / sampleRate + padding;
        if (frameLength > file.size() - at)
        {
            return false;
        }
        at += frameLength;
    }
    return true;
}

std::span<const uint8_t> GreetingMusic(const Definition& definition, bool shortGreeting) noexcept
{
    return shortGreeting && !definition.musicShort.empty() ? std::span<const uint8_t>(definition.musicShort) : std::span<const uint8_t>(definition.music);
}

std::span<const uint8_t> VoiceMusic(const Definition& definition, uint32_t code) noexcept
{
    const auto found = std::ranges::find(definition.voice.clips, code, &VoiceClip::code);
    return found == definition.voice.clips.end() ? std::span<const uint8_t>() : std::span<const uint8_t>(found->bytes);
}

bool VoiceConflicts(const Definition& first, const Definition& second)
{
    for (const auto& firstClip : first.voice.clips)
    {
        for (const auto& secondClip : second.voice.clips)
        {
            const std::string firstBasename   = first.voice.stem + std::to_string(firstClip.code);
            const std::string secondBasename  = second.voice.stem + std::to_string(secondClip.code);
            const std::string firstCodeEntry  = first.voice.code + std::to_string(firstClip.code);
            const std::string secondCodeEntry = second.voice.code + std::to_string(secondClip.code);
            if (firstBasename == secondBasename || firstCodeEntry == secondCodeEntry)
            {
                return true;
            }
        }
    }
    return false;
}

std::optional<Definition> LoadDefinition(const std::filesystem::path& folder, std::string_view definitionFile, std::string& error)
{
    std::vector<uint8_t> text;
    if (!readFile(folder / definitionFile, text))
    {
        error = std::string(definitionFile) + ": cannot read the file, or it is over " + std::to_string(kFileSizeLimit) + " bytes";
        return std::nullopt;
    }
    auto definition = ParseDefinition(std::string_view(reinterpret_cast<const char*>(text.data()), text.size()), error);
    if (!definition)
    {
        error = std::string(definitionFile) + ": " + error;
        return std::nullopt;
    }
    if (!readImage(folder, kIconFile, false, definition->icon, error) ||
        !readImage(folder, kLeaderFile, false, definition->leaderSmall, error) ||
        !readImage(folder, kLeaderLargeFile, true, definition->leaderLarge, error))
    {
        return std::nullopt;
    }
    if (definition->winAchievementEnabled &&
        !readImage(folder, kAchievementWinFile, false, definition->achievementWin, error))
    {
        return std::nullopt;
    }
    bool hasMusic = false;
    if (!readMusic(folder, kMusicFile, definition->music, hasMusic, error))
    {
        return std::nullopt;
    }
    bool hasShort = false;
    if (hasMusic && !readMusic(folder, kMusicShortFile, definition->musicShort, hasShort, error))
    {
        return std::nullopt;
    }
    if (!readVoiceFiles(folder, definition->voice, error))
    {
        return std::nullopt;
    }
    return definition;
}

void SetLoaded(std::vector<Loaded> loaded)
{
    if (loaded.size() > kMaxCustomCivilizations)
    {
        loaded.resize(kMaxCustomCivilizations);
    }
    const Fingerprint fingerprint = MappingFingerprint(loaded);
    g_loaded.store(loaded.empty() ? nullptr : new LoadedSet{ std::move(loaded), fingerprint }, std::memory_order_release);
}

Fingerprint LoadedFingerprint() noexcept
{
    const LoadedSet* set = g_loaded.load(std::memory_order_acquire);
    return set ? set->fingerprint : Fingerprint{};
}

bool IsEmptyFingerprint(const Fingerprint& fingerprint) noexcept
{
    return std::all_of(fingerprint.begin(), fingerprint.end(), [](uint8_t byte)
                       {
                           return byte == 0;
                       });
}

Fingerprint MappingFingerprint(std::span<const Loaded> loaded)
{
    if (loaded.empty())
    {
        return {};
    }
    std::string input  = "rerevved custom civilization mapping 1";
    const auto  putU32 = [&input](uint32_t value)
    {
        for (unsigned shift = 0; shift < 32; shift += 8)
        {
            input.push_back(static_cast<char>(value >> shift));
        }
    };
    const auto putBytes = [&](const char* data, size_t size)
    {
        putU32(static_cast<uint32_t>(size));
        input.append(data, size);
    };
    const auto putText = [&](const std::string& text)
    {
        putBytes(text.data(), text.size());
    };
    const auto putFile = [&](const std::vector<uint8_t>& file)
    {
        putBytes(reinterpret_cast<const char*>(file.data()), file.size());
    };
    putU32(static_cast<uint32_t>(loaded.size()));
    for (size_t slot = 0; slot < loaded.size(); ++slot)
    {
        const Definition& definition = loaded[slot].definition;
        putU32(static_cast<uint32_t>(kFirstCustomCivilization) + static_cast<uint32_t>(slot));
        putText(loaded[slot].packageId);
        putText(loaded[slot].packageVersion);
        putText(definition.civilization);
        putText(definition.leader);
        for (const std::string& city : definition.cities)
        {
            putText(city);
        }
        putU32(definition.colour);
        putText(definition.startingBonus);
        putText(definition.specialUnits);
        for (const std::string& bonus : definition.eraBonuses)
        {
            putText(bonus);
        }
        putFile(definition.icon);
        putFile(definition.leaderSmall);
        putFile(definition.leaderLarge);
        // Keep the digest byte-identical for packages that do not opt in.
        if (!definition.achievementWin.empty())
        {
            putFile(definition.achievementWin);
        }
        putFile(definition.music);
        putFile(definition.musicShort);
        if (!definition.voice.clips.empty())
        {
            putText(definition.voice.stem);
            putText(definition.voice.code);
            putText(definition.voice.directory);
            putU32(static_cast<uint32_t>(definition.voice.clips.size()));
            for (const VoiceClip& clip : definition.voice.clips)
            {
                putU32(clip.code);
                putFile(clip.bytes);
            }
        }
    }

    const std::string hex = rex::crypto::sha256(input);
    Fingerprint       fingerprint{};
    const auto        nibble = [](char c)
    {
        return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    };
    for (size_t index = 0; index < fingerprint.size() && 2 * index + 1 < hex.size(); ++index)
    {
        fingerprint[index] = static_cast<uint8_t>(nibble(hex[2 * index]) << 4 | nibble(hex[2 * index + 1]));
    }
    return fingerprint;
}

const Definition* Find(int32_t civilization) noexcept
{
    const Loaded* loaded = findLoaded(civilization);
    return loaded ? &loaded->definition : nullptr;
}

size_t LoadedCount() noexcept
{
    const LoadedSet* set = g_loaded.load(std::memory_order_acquire);
    return set ? set->items.size() : 0;
}

bool HasMusic(int32_t civilization) noexcept
{
    const Loaded* loaded = findLoaded(civilization);
    return loaded && !loaded->definition.music.empty();
}

bool AnyMusic() noexcept
{
    const LoadedSet* set = g_loaded.load(std::memory_order_acquire);
    return set && std::any_of(set->items.begin(), set->items.end(), [](const Loaded& loaded)
                              {
                                  return !loaded.definition.music.empty();
                              });
}

bool HasVoice(int32_t civilization) noexcept
{
    const Loaded* loaded = findLoaded(civilization);
    return loaded && !loaded->definition.voice.clips.empty();
}

bool AnyVoice() noexcept
{
    const LoadedSet* set = g_loaded.load(std::memory_order_acquire);
    return set && std::any_of(set->items.begin(), set->items.end(), [](const Loaded& loaded)
                              {
                                  return !loaded.definition.voice.clips.empty();
                              });
}

std::string_view PackageId(int32_t civilization) noexcept
{
    const Loaded* loaded = findLoaded(civilization);
    return loaded ? std::string_view(loaded->packageId) : std::string_view();
}

} // namespace rerevved::custom_civilization
