#include "custom_civilization_probe.h"

#include "ai_civilizations.h"
#include "civilization_bonus_rules.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/mod_script.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_INT32(custom_civilization_ai, 1, "ReRevved", "Custom civilizations for AI players in the next new game; single-player games without a scenario only; 0 never, 1 join the draw as equals, 2 every loaded one is placed")
    .range(0, 2);

namespace rerevved::custom_civilization_probe
{

bool Enabled() noexcept
{
    return custom_civilization::LoadedCount() != 0;
}

void LoadFromPackages(const rex::system::ModCatalog& catalog)
{
    std::vector<const rex::system::ModPackage*> packages;
    for (const auto& package : catalog.packages)
    {
        if (package.active && package.content_kind == custom_civilization::kContentKind)
        {
            packages.push_back(&package);
        }
    }
    std::ranges::sort(packages, {}, [](const rex::system::ModPackage* package)
                      {
                          return package->active_order.value_or(SIZE_MAX);
                      });
    std::vector<custom_civilization::Loaded> loaded;
    for (const auto* package : packages)
    {
        if (loaded.size() == custom_civilization::kMaxCustomCivilizations)
        {
            REXLOG_WARN("Custom civilization: package {} ignored, only {} are used", package->id, custom_civilization::kMaxCustomCivilizations);
            continue;
        }
        try
        {
            std::optional<custom_civilization::Definition> definition;
            std::string                                    error = "the manifest names no definition file";
            if (!package->content_definition.empty())
            {
                if (rex::system::IsSafeModPackageFile(package->mod_root, package->content_definition))
                {
                    definition = custom_civilization::LoadDefinition(package->mod_root, package->content_definition, error);
                }
                else
                {
                    error = package->content_definition + ": not a plain file in the package";
                }
            }
            if (!definition)
            {
                REXLOG_ERROR("Custom civilization: package {} rejected, {}", package->id, error);
                continue;
            }
            const auto conflict = std::ranges::find_if(loaded, [&definition](const custom_civilization::Loaded& existing)
                                                       {
                                                           return custom_civilization::VoiceConflicts(existing.definition, *definition);
                                                       });
            if (conflict != loaded.end())
            {
                REXLOG_ERROR("Custom civilization: package {} rejected, voice IDs or file names conflict with package {}", package->id, conflict->packageId);
                continue;
            }
            REXLOG_INFO("Custom civilization: package {} loaded as {} led by {}", package->id, definition->civilization, definition->leader);
            loaded.push_back({ package->id, std::move(*definition), package->version });
        }
        catch (const std::exception& failure)
        {
            REXLOG_ERROR("Custom civilization: package {} not loaded, {}", package->id, failure.what());
        }
    }
    std::array<std::string_view, custom_civilization::kMaxCustomCivilizations> ids{};
    const size_t                                                               count = loaded.size();
    for (size_t slot = 0; slot < count; ++slot)
    {
        ids[slot] = loaded[slot].packageId;
    }
    custom_civilization::SetLoaded(std::move(loaded));
    civilization_bonus::SetLoadedPackages(std::span<const std::string_view>(ids.data(), count));
}

std::vector<std::string> LoadedPackageIds()
{
    std::vector<std::string> ids;
    for (size_t slot = 0; slot < custom_civilization::LoadedCount(); ++slot)
    {
        ids.emplace_back(custom_civilization::PackageId(SlotCivilization(slot)));
    }
    return ids;
}

std::string ArtText(size_t slot, SelectionArt art)
{
    return (art == SelectionArt::Primary ? "civ" : "alt") + std::to_string(SlotCivilization(slot));
}

std::string IconExportName(size_t slot, SelectionArt art)
{
    return "CIV_" + ArtText(slot, art);
}

std::string IconFileName(size_t slot, SelectionArt art)
{
    return IconExportName(slot, art) + ".dds";
}

std::string LeaderPortraitName(size_t slot, bool large, SelectionArt art)
{
    return std::string(large ? "LDR_Lrg_" : "LDR_") + ArtText(slot, art) + ".dds";
}

std::string NumberedLeaderPortraitName(size_t slot, bool large)
{
    return std::string(large ? "LDR_Lrg_" : "LDR_") + std::to_string(SlotCivilization(slot)) + ".dds";
}

std::array<std::string, kSelectionRowStrings> BuildSelectionRow(const custom_civilization::Definition& definition, size_t slot, uint32_t screen)
{
    static constexpr std::array<std::string_view, custom_civilization::kEraCount> kEraHeadings = { "Ancient:", "Medieval:", "Industrial:", "Modern:" };
    std::string                                                                   eras;
    for (size_t i = 0; i < kEraHeadings.size(); ++i)
    {
        eras += i == 0 ? "" : "\n";
        eras += kEraHeadings[i];
        eras += "\n";
        eras += definition.eraBonuses[i];
    }
    return {
        ArtText(slot, screen % 2 == 0 ? SelectionArt::Alternate : SelectionArt::Primary),
        definition.leader,
        definition.civilization,
        eras,
        definition.startingBonus,
        "Special Units",
        definition.specialUnits,
        "",
        "",
        "17",
        "dim",
        "18",
        "dim",
        "19",
        "dim",
        "20",
        "dim",
    };
}

int32_t RaisedNameTableCount(int32_t nativeCount) noexcept
{
    // City names use records 16 * civilization + n and 256 for the Barbarian.
    switch (nativeCount)
    {
        case 257:
            return 320;
        case 17:
            return 20;
        default:
            return nativeCount;
    }
}

int32_t RaisedUnitNameCount(int32_t nativeCount) noexcept
{
    return nativeCount == 128 ? 160 : nativeCount;
}

int32_t UniqueUnitOwner() noexcept
{
    for (size_t slot = 0; slot < custom_civilization::LoadedCount(); ++slot)
    {
        const auto* definition = custom_civilization::Find(SlotCivilization(slot));
        if (definition && definition->uniqueUnit)
        {
            return SlotCivilization(slot);
        }
    }
    return -1;
}

std::optional<uint32_t> UniqueUnitNameRecord(int32_t civilization, int32_t unitType) noexcept
{
    if (!IsCustomCivilization(civilization) || civilization != UniqueUnitOwner())
    {
        return std::nullopt;
    }
    const auto& unit = custom_civilization::Find(civilization)->uniqueUnit;
    return unit->unitType == unitType ? std::optional<uint32_t>(kUniqueUnitNameRecord) : std::nullopt;
}

namespace
{

bool isCustomRow(uint32_t row) noexcept
{
    return row >= static_cast<uint32_t>(kFirstCustomCivilization) && row < static_cast<uint32_t>(kFirstCustomCivilization + kCustomCivilizationCount);
}

} // namespace

uint32_t AliasRowIndex(uint32_t index, uint32_t stride) noexcept
{
    if (stride == 0 || !isCustomRow(index / stride))
    {
        return index;
    }
    return index - (index / stride - static_cast<uint32_t>(kAliasCivilization)) * stride;
}

uint32_t EraRowIndex(uint32_t index, uint32_t rowsAddress) noexcept
{
    const uint32_t row = index / kEraAbilityRowSize;
    if (rowsAddress == 0 || !isCustomRow(row))
    {
        return index;
    }
    // The guest adds this to the table base modulo 2^32.
    return rowsAddress + (row - static_cast<uint32_t>(kFirstCustomCivilization)) * kEraAbilityRowSize - kEraAbilityTable + index % kEraAbilityRowSize;
}

int32_t ProbeAbilitySlot(int32_t ability) noexcept
{
    if (ability < kProbeAbilityBase || ability >= kProbeAbilityEnd)
    {
        return -1;
    }
    return (ability - kProbeAbilityBase) / static_cast<int32_t>(custom_civilization::kEraCount);
}

std::string ProbeAbilityTemplate(std::string_view textTemplate, int32_t ability)
{
    const int32_t slot       = ProbeAbilitySlot(ability);
    const size_t  at         = textTemplate.find(kAbilityTextToken);
    const auto*   definition = slot < 0 ? nullptr : custom_civilization::Find(SlotCivilization(static_cast<size_t>(slot)));
    if (!definition || at == std::string_view::npos)
    {
        return {};
    }
    const size_t era = static_cast<size_t>(ability - kProbeAbilityBase) % custom_civilization::kEraCount;
    std::string  out(textTemplate.substr(0, at));
    out += definition->eraBonuses[era];
    out += textTemplate.substr(at + kAbilityTextToken.size());
    return out;
}

namespace
{

bool sameFileName(std::string_view left, std::string_view right) noexcept
{
    if (left.size() != right.size())
    {
        return false;
    }
    for (size_t i = 0; i < left.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(left[i])) != std::tolower(static_cast<unsigned char>(right[i])))
        {
            return false;
        }
    }
    return true;
}

} // namespace

std::optional<size_t> IconFileSlot(std::string_view requestedName)
{
    for (size_t slot = 0; slot < custom_civilization::kMaxCustomCivilizations; ++slot)
    {
        if (sameFileName(requestedName, IconFileName(slot)) || sameFileName(requestedName, IconFileName(slot, SelectionArt::Alternate)))
        {
            return slot;
        }
    }
    return std::nullopt;
}

bool IsProbePortraitFile(std::string_view requestedName) noexcept
{
    return sameFileName(requestedName, kProbePortraitFileName);
}

std::optional<PortraitFile> LeaderPortraitFile(std::string_view requestedName)
{
    for (size_t slot = 0; slot < custom_civilization::kMaxCustomCivilizations; ++slot)
    {
        for (const bool large : { false, true })
        {
            if (sameFileName(requestedName, LeaderPortraitName(slot, large)) || sameFileName(requestedName, LeaderPortraitName(slot, large, SelectionArt::Alternate)) ||
                sameFileName(requestedName, NumberedLeaderPortraitName(slot, large)))
            {
                return PortraitFile{ slot, large };
            }
        }
    }
    return std::nullopt;
}

// A retained ChooseCiv can rebuild the rows after a match without running
// the art lookups. Give each reopening its own movie key, keeping the path
// and extension the guest passes to the loader.
std::string SelectionMovieCopyName(std::string_view requestedName, uint32_t screen)
{
    if (screen < 2 || ProbeMovieFromName(requestedName) != ProbeMovie::Selection)
    {
        return {};
    }
    std::string name(requestedName);
    const auto  dot = name.find_last_of("./\\");
    name.insert(dot != std::string::npos && name[dot] == '.' ? dot : name.size(), "_rr" + std::to_string(screen));
    return name.size() < kMovieNameBufferSize ? name : std::string{};
}

namespace
{

constexpr std::string_view kIconStem   = "GFX_CivIcon";
constexpr std::string_view kFlagPrefix = "GFX_RRFlag";
static_assert(kFlagPrefix.size() + 1 == kIconStem.size());

} // namespace

bool RefreshSelectionIcon(std::span<uint8_t> movie, size_t index)
{
    // ChooseCiv loads its flag separately. Change only the loadClip URL
    // to request it again when the parent selection screen reopens.
    static constexpr char      pattern[] = "iconTarget\0GFX_CivIcon.swf\0loadClip";
    constexpr std::string_view target(pattern, sizeof(pattern));
    if (movie.empty() || index >= kFlagCopyCount)
    {
        return false;
    }
    const std::string_view bytes(reinterpret_cast<const char*>(movie.data()), movie.size());
    const auto             at = bytes.find(target);
    if (at == bytes.npos || bytes.find(target, at + 1) != bytes.npos)
    {
        return false;
    }
    auto* name = movie.data() + at + sizeof("iconTarget");
    std::memcpy(name, kFlagPrefix.data(), kFlagPrefix.size());
    name[kFlagPrefix.size()] = static_cast<uint8_t>('0' + index);
    return true;
}

ProbeMovie ProbeMovieFromName(std::string_view requestedName) noexcept
{
    const size_t slash = requestedName.find_last_of("/\\");
    if (slash != std::string_view::npos)
    {
        requestedName.remove_prefix(slash + 1);
    }
    requestedName = requestedName.substr(0, requestedName.find_last_of('.'));
    if (requestedName.size() == kIconStem.size() && sameFileName(requestedName.substr(0, kFlagPrefix.size()), kFlagPrefix) &&
        requestedName.back() >= '0' && requestedName.back() <= '9')
    {
        return ProbeMovie::IconCopy;
    }
    if (sameFileName(requestedName, kIconStem))
    {
        return ProbeMovie::Icon;
    }
    if (sameFileName(requestedName, "gfx_chooseciv"))
    {
        return ProbeMovie::Selection;
    }
    constexpr std::string_view prefix = "gfx_chooseciv_rr";
    if (requestedName.size() > prefix.size() && sameFileName(requestedName.substr(0, prefix.size()), prefix) &&
        requestedName.find_first_not_of("0123456789", prefix.size()) == std::string_view::npos)
    {
        return ProbeMovie::SelectionCopy;
    }
    if (sameFileName(requestedName, "gfx_stagingscreen"))
    {
        return ProbeMovie::Staging;
    }
    for (const std::string_view thumbnail : kLeaderThumbnailMovies)
    {
        if (sameFileName(requestedName, thumbnail))
        {
            return ProbeMovie::LeaderThumbnail;
        }
    }
    return ProbeMovie::None;
}

namespace
{

constexpr uint32_t kTagEnd         = 0;
constexpr uint32_t kTagShowFrame   = 1;
constexpr uint32_t kTagShape       = 2;
constexpr uint32_t kTagAction      = 12;
constexpr uint32_t kTagPlace       = 26;
constexpr uint32_t kTagShape3      = 32;
constexpr uint32_t kTagSprite      = 39;
constexpr uint32_t kTagFrameLabel  = 43;
constexpr uint32_t kTagExport      = 56;
constexpr uint32_t kTagImage       = 1001;
constexpr uint32_t kLongTagLength  = 0x3F;
constexpr uint32_t kMovieHeaderMin = 9;

struct MovieTag
{
    size_t   at     = 0;
    size_t   body   = 0;
    uint32_t code   = 0;
    uint32_t length = 0;
};

uint16_t readU16(std::span<const uint8_t> data, size_t at) noexcept
{
    return static_cast<uint16_t>(data[at] | (data[at + 1] << 8));
}

void writeU16(std::vector<uint8_t>& data, size_t at, uint32_t value) noexcept
{
    data[at]     = static_cast<uint8_t>(value);
    data[at + 1] = static_cast<uint8_t>(value >> 8);
}

size_t rectBytes(uint8_t first) noexcept
{
    return (5 + (first >> 3) * 4 + 7) / 8;
}

std::optional<MovieTag> readTag(std::span<const uint8_t> data, size_t at) noexcept
{
    if (at + 2 > data.size())
    {
        return std::nullopt;
    }
    const uint32_t head = readU16(data, at);
    MovieTag       tag{ at, at + 2, head >> 6, head & kLongTagLength };
    if (tag.length == kLongTagLength)
    {
        if (at + 6 > data.size())
        {
            return std::nullopt;
        }
        tag.length = readU16(data, at + 2) | (static_cast<uint32_t>(readU16(data, at + 4)) << 16);
        tag.body   = at + 6;
    }
    if (tag.length > data.size() - tag.body)
    {
        return std::nullopt;
    }
    return tag;
}

void appendTag(std::vector<uint8_t>& out, uint32_t code, std::span<const uint8_t> body)
{
    const uint32_t shortLength = body.size() < kLongTagLength ? static_cast<uint32_t>(body.size()) : kLongTagLength;
    const uint32_t head        = (code << 6) | shortLength;
    out.push_back(static_cast<uint8_t>(head));
    out.push_back(static_cast<uint8_t>(head >> 8));
    if (shortLength == kLongTagLength)
    {
        for (uint32_t shift = 0; shift < 32; shift += 8)
        {
            out.push_back(static_cast<uint8_t>(body.size() >> shift));
        }
    }
    out.insert(out.end(), body.begin(), body.end());
}

void appendText(std::vector<uint8_t>& out, std::string_view text)
{
    out.insert(out.end(), text.begin(), text.end());
}

} // namespace

std::vector<uint8_t> PatchIconMovie(std::span<const uint8_t> movie, size_t slots)
{
    if (movie.size() < kMovieHeaderMin || slots < 1 || slots > custom_civilization::kMaxCustomCivilizations)
    {
        return {};
    }
    const size_t            start = 8 + rectBytes(movie[8]) + 4;
    const std::string       label = "symbol" + std::to_string(kFirstCustomCivilization);
    std::optional<size_t>   action;
    std::optional<size_t>   end;
    std::optional<MovieTag> labelTag;
    std::optional<MovieTag> shape;
    std::optional<MovieTag> place;
    std::optional<MovieTag> lastImage;
    uint32_t                maxId = 0;
    for (size_t at = start; !end;)
    {
        const auto tag = readTag(movie, at);
        if (!tag)
        {
            return {};
        }
        const bool defines = tag->code == kTagImage || tag->code == kTagShape || tag->code == kTagShape3 || tag->code == kTagSprite;
        if (defines && tag->length >= 2)
        {
            maxId = std::max<uint32_t>(maxId, readU16(movie, tag->body));
        }
        if (tag->code == kTagImage && tag->length >= 8)
        {
            lastImage = tag;
        }
        if (tag->code == kTagAction && !action)
        {
            action = tag->at;
        }
        if (tag->code == kTagFrameLabel && tag->length == label.size() + 1 &&
            std::memcmp(movie.data() + tag->body, label.c_str(), label.size() + 1) == 0)
        {
            labelTag = tag;
        }
        else if (labelTag && tag->code == kTagShape && !shape)
        {
            shape = tag;
        }
        else if (labelTag && tag->code == kTagPlace && !place)
        {
            place = tag;
        }
        if (tag->code == kTagEnd)
        {
            end = tag->at;
        }
        at = tag->body + tag->length;
    }
    if (!action || !labelTag || !shape || !place || !lastImage || *action > labelTag->at || shape->length < 3)
    {
        return {};
    }
    // Shape: id, bounds, one bitmap fill style whose bitmap follows its type.
    const size_t fill = 2 + rectBytes(movie[shape->body + 2]);
    if (shape->length < fill + 4 || movie[shape->body + fill] != 1 || (movie[shape->body + fill + 1] & 0xFC) != 0x40)
    {
        return {};
    }
    const size_t   bitmapAt     = shape->body + fill + 2;
    const uint32_t shapeId      = readU16(movie, shape->body);
    const uint32_t randomBitmap = readU16(movie, bitmapAt);
    // One frame group per numeric label (including moved Random), plus
    // two named groups per slot, each with its own texture binding.
    const uint32_t images = static_cast<uint32_t>(slots * 2);
    const uint32_t groups = static_cast<uint32_t>(slots) + images;
    const uint32_t added  = images + groups;
    if (place->length != 5 || (movie[place->body] & 2) == 0 || readU16(movie, place->body + 3) != shapeId || maxId > 0xFFFF - added)
    {
        return {};
    }
    const auto imageId = [maxId](size_t slot)
    {
        return maxId + 1 + static_cast<uint32_t>(slot);
    };

    std::vector<uint8_t> out(movie.begin(), movie.begin() + *action);
    out.reserve(movie.size() + 512 * slots);
    for (size_t i = 0; i < images; ++i)
    {
        const auto           art        = i < slots ? SelectionArt::Primary : SelectionArt::Alternate;
        const uint32_t       id         = imageId(i);
        const std::string    exportName = IconExportName(i % slots, art);
        const std::string    fileName   = IconFileName(i % slots, art);
        std::vector<uint8_t> body{ static_cast<uint8_t>(id), static_cast<uint8_t>(id >> 8) };
        body.insert(body.end(), movie.begin() + lastImage->body + 2, movie.begin() + lastImage->body + 8);
        body.push_back(static_cast<uint8_t>(exportName.size()));
        appendText(body, exportName);
        body.push_back(static_cast<uint8_t>(fileName.size()));
        appendText(body, fileName);
        appendTag(out, kTagImage, body);
        body = { 1, 0, static_cast<uint8_t>(id), static_cast<uint8_t>(id >> 8) };
        appendText(body, exportName);
        body.push_back(0);
        appendTag(out, kTagExport, body);
    }
    const size_t shift = out.size() - *action;
    out.insert(out.end(), movie.begin() + *action, movie.begin() + *end);
    writeU16(out, bitmapAt + shift, imageId(0));

    const size_t afterLabel = labelTag->body + labelTag->length;
    uint32_t     frames     = 0;
    for (size_t at = afterLabel; at < *end;)
    {
        const auto tag = readTag(movie, at);
        frames += tag->code == kTagShowFrame ? 1 : 0;
        at = tag->body + tag->length;
    }
    const auto appendFrames = [&](std::string_view text, uint32_t newShape, uint32_t bitmap)
    {
        std::vector<uint8_t> name;
        appendText(name, "symbol");
        appendText(name, text);
        name.push_back(0);
        appendTag(out, kTagFrameLabel, name);
        const size_t base = out.size();
        out.insert(out.end(), movie.begin() + afterLabel, movie.begin() + *end);
        writeU16(out, base + shape->body - afterLabel, newShape);
        writeU16(out, base + bitmapAt - afterLabel, bitmap);
        writeU16(out, base + place->body + 3 - afterLabel, newShape);
    };
    uint32_t nextShape = imageId(images);
    appendFrames(kSelectionRandomMoved, nextShape++, randomBitmap);
    for (size_t slot = 1; slot < slots; ++slot)
    {
        appendFrames(std::to_string(SlotCivilization(slot)), nextShape++, imageId(slot));
    }
    for (size_t i = 0; i < images; ++i)
    {
        const auto art = i < slots ? SelectionArt::Primary : SelectionArt::Alternate;
        appendFrames(ArtText(i % slots, art), nextShape++, imageId(i));
    }
    out.insert(out.end(), movie.begin() + *end, movie.end());

    writeU16(out, 4, static_cast<uint32_t>(out.size()));
    writeU16(out, 6, static_cast<uint32_t>(out.size() >> 16));
    writeU16(out, start - 2, readU16(movie, start - 2) + groups * frames);
    return out;
}

namespace
{

// Thumbnail copy of the portrait name lookup: the barbarian name store into
// register 1, a jump of 10 over the fallback store, the fallback store, then
// push register 1 and return. It has no positions.
constexpr std::array<uint8_t, 10> kStoreConstant     = { 0x96, 0x02, 0x00, 0x08, 0, 0x87, 0x01, 0x00, 0x01, 0x17 };
constexpr std::array<uint8_t, 11> kCompare           = { 0x96, 0x04, 0x00, 0x04, 0x00, 0x08, 0, 0x66, 0x9D, 0x02, 0x00 };
constexpr std::array<uint8_t, 11> kThumbnailTail     = { 0x99, 0x02, 0x00, 0x0A, 0x00, 0x96, 0x02, 0x00, 0x08, 0, 0x87 };
constexpr std::array<uint8_t, 10> kThumbnailEnd      = { 0x01, 0x00, 0x01, 0x17, 0x96, 0x02, 0x00, 0x04, 0x01, 0x3E };
constexpr size_t                  kStoreConstantAt   = 4;
constexpr size_t                  kCompareConstantAt = 6;
constexpr size_t                  kCompareOperatorAt = 7;
constexpr size_t                  kThumbnailSpan     = kStoreConstant.size() + kThumbnailTail.size() + kThumbnailEnd.size();

// Copy with positions: the barbarian store ends in a jump of 32 over the
// fallback and position stores.
constexpr std::array<uint8_t, 9> kJump         = { 0x99, 0x02, 0x00, 0x20, 0x00, 0x96, 0x02, 0x00, 0x08 };
constexpr std::array<uint8_t, 8> kJumpTail     = { 0x87, 0x01, 0x00, 0x01, 0x17, 0x96, 0x07, 0x00 };
constexpr size_t                 kTailAt       = kJump.size() + 1;
constexpr size_t                 kPositionSpan = kStoreConstant.size() + kTailAt + kJumpTail.size();
// The entry before the barbarian store places England's portrait at (380, 3),
// the highest slot, then jumps to the return.
constexpr std::array<uint8_t, 25> kHighPlace     = { 0x96, 0x07, 0x00, 0x08, 0x04, 0x07, 0x7C, 0x01, 0x00, 0x00, 0x1D, 0x96, 0x07, 0x00, 0x08, 0x05, 0x07, 0x03, 0x00, 0x00, 0x00, 0x1D, 0x99, 0x02, 0x00 };
constexpr size_t                  kHighPlaceSpan = kHighPlace.size() + 2;

bool matchesAt(std::span<const uint8_t> movie, size_t at, std::span<const uint8_t> pattern, size_t constantAt, std::optional<uint8_t> constant) noexcept
{
    if (at + pattern.size() > movie.size())
    {
        return false;
    }
    for (size_t i = 0; i < pattern.size(); ++i)
    {
        const bool free = i == constantAt && !constant;
        if (!free && movie[at + i] != (i == constantAt ? *constant : pattern[i]))
        {
            return false;
        }
    }
    return true;
}

struct ThumbnailLookup
{
    size_t  at;
    uint8_t constant; // constant pool index
};

std::optional<ThumbnailLookup> findThumbnailLookup(std::span<const uint8_t> movie) noexcept
{
    std::optional<ThumbnailLookup> found;
    for (size_t at = 0; at + kThumbnailSpan <= movie.size(); ++at)
    {
        if (matchesAt(movie, at, kStoreConstant, kStoreConstantAt, std::nullopt) &&
            matchesAt(movie, at + kStoreConstant.size(), kThumbnailTail, 9, std::nullopt) &&
            std::memcmp(movie.data() + at + kStoreConstant.size() + kThumbnailTail.size(), kThumbnailEnd.data(), kThumbnailEnd.size()) == 0)
        {
            if (found)
            {
                return std::nullopt;
            }
            found = ThumbnailLookup{ at, movie[at + kStoreConstantAt] };
        }
    }
    return found;
}

std::optional<ThumbnailLookup> findPositionedLookup(std::span<const uint8_t> movie) noexcept
{
    std::optional<ThumbnailLookup> found;
    for (size_t at = 0; at + kPositionSpan <= movie.size(); ++at)
    {
        const size_t jumpAt = at + kStoreConstant.size();
        if (matchesAt(movie, at, kStoreConstant, kStoreConstantAt, std::nullopt) &&
            std::memcmp(movie.data() + jumpAt, kJump.data(), kJump.size()) == 0 &&
            std::memcmp(movie.data() + jumpAt + kTailAt, kJumpTail.data(), kJumpTail.size()) == 0)
        {
            if (found)
            {
                return std::nullopt;
            }
            found = ThumbnailLookup{ at, movie[at + kStoreConstantAt] };
        }
    }
    return found;
}

} // namespace

uint32_t PatchSelectionMovie(std::span<uint8_t> movie) noexcept
{
    // The lookup's string table ends its number entries with the barbarian name,
    // -1 and Random's 17.
    static constexpr std::string_view kBefore = { "barbarian\0-1\0", 13 };
    static constexpr std::string_view kNative = { "17\0", 3 };
    // The unused entry ends in a jump over the fallback name and position; it
    // jumps back to England's position instead.
    // Ten bytes before it, the lookup stores a constant name II in register 1
    // when register 0 (the lower-cased input) equals II. Storing register 0 on
    // string greater makes every text above the renamed entry its own name.
    static constexpr std::array<uint8_t, 5> kPushInput     = { 0x96, 0x02, 0x00, 0x04, 0x00 };
    constexpr uint8_t                       kStringGreater = 0x68;
    const size_t                            span           = kBefore.size() + kNative.size();
    const auto                              matches        = [&movie](size_t at, std::span<const uint8_t> pattern, size_t constantAt, std::optional<uint8_t> constant)
    {
        return matchesAt(movie, at, pattern, constantAt, constant);
    };
    const auto isPool = [&](size_t at)
    {
        return at + span <= movie.size() && std::memcmp(movie.data() + at, kBefore.data(), kBefore.size()) == 0 &&
               std::memcmp(movie.data() + at + kBefore.size(), kNative.data(), kNative.size()) == 0;
    };

    uint32_t poolMatches = 0;
    for (size_t at = 0; at + span <= movie.size(); ++at)
    {
        poolMatches += isPool(at) ? 1 : 0;
    }
    size_t jumpAt      = 0;
    size_t jumpMatches = 0;
    for (size_t at = kStoreConstant.size(); at + kTailAt + kJumpTail.size() <= movie.size(); ++at)
    {
        if (std::memcmp(movie.data() + at, kJump.data(), kJump.size()) == 0 &&
            std::memcmp(movie.data() + at + kTailAt, kJumpTail.data(), kJumpTail.size()) == 0 &&
            matches(at - kStoreConstant.size(), kStoreConstant, kStoreConstantAt, std::nullopt))
        {
            jumpAt = at;
            ++jumpMatches;
        }
    }
    if (poolMatches == 0 || jumpMatches != 1)
    {
        return 0;
    }
    const size_t storeAt = jumpAt - kStoreConstant.size();
    if (storeAt < kHighPlaceSpan || std::memcmp(movie.data() + storeAt - kHighPlaceSpan, kHighPlace.data(), kHighPlace.size()) != 0)
    {
        return 0;
    }
    const auto    toPlace        = static_cast<uint16_t>(-static_cast<int32_t>(kHighPlaceSpan + kStoreConstant.size() + 5));
    const uint8_t constant       = movie[storeAt + kStoreConstantAt];
    size_t        compareAt      = 0;
    size_t        compareMatches = 0;
    for (size_t at = 0; at + kCompare.size() <= movie.size(); ++at)
    {
        if (matches(at, kCompare, kCompareConstantAt, constant))
        {
            compareAt = at;
            ++compareMatches;
        }
    }
    if (compareMatches != 1)
    {
        return 0;
    }
    const auto thumbnail = findThumbnailLookup(movie);
    if (!thumbnail)
    {
        return 0;
    }
    const size_t          thumbnailAt       = thumbnail->at;
    const uint8_t         thumbnailConstant = thumbnail->constant;
    std::optional<size_t> thumbnailCompare;
    for (size_t at = 0; at + kCompare.size() <= thumbnailAt; ++at)
    {
        if (matches(at, kCompare, kCompareConstantAt, thumbnailConstant))
        {
            thumbnailCompare = at;
        }
    }
    if (!thumbnailCompare || *thumbnailCompare == compareAt)
    {
        return 0;
    }

    std::memcpy(movie.data() + thumbnailAt, kPushInput.data(), kPushInput.size());
    movie[*thumbnailCompare + kCompareOperatorAt] = kStringGreater;
    for (size_t at = 0; at + span <= movie.size(); ++at)
    {
        if (isPool(at))
        {
            std::memcpy(movie.data() + at + kBefore.size(), kSelectionRandomMoved.data(), kSelectionRandomMoved.size());
            std::memcpy(movie.data() + at, kSelectionReplacementEntry.data(), kSelectionReplacementEntry.size());
        }
    }
    movie[jumpAt + 3] = static_cast<uint8_t>(toPlace);
    movie[jumpAt + 4] = static_cast<uint8_t>(toPlace >> 8);
    std::memcpy(movie.data() + storeAt, kPushInput.data(), kPushInput.size());
    movie[compareAt + kCompareOperatorAt] = kStringGreater;
    return poolMatches + 5;
}

namespace
{

constexpr uint8_t kActionConstantPool = 0x88;
constexpr size_t  kCompareSize        = kCompare.size() + 2;
constexpr size_t  kIfSize             = 5;
constexpr size_t  kJumpSize           = 5;
constexpr int     kMaxSpriteDepth     = 8;

struct LookupCompare
{
    uint8_t constant;
    size_t  target;
};

std::optional<LookupCompare> lookupCompareAt(std::span<const uint8_t> movie, size_t at) noexcept
{
    if (!matchesAt(movie, at, kCompare, kCompareConstantAt, std::nullopt) || at + kCompareSize > movie.size())
    {
        return std::nullopt;
    }
    const auto offset = static_cast<int16_t>(readU16(movie, at + kCompare.size()));
    return LookupCompare{ movie[at + kCompareConstantAt], static_cast<size_t>(static_cast<int64_t>(at + kCompareSize) + offset) };
}

std::optional<std::string_view> poolEntry(std::span<const uint8_t> movie, size_t body, size_t length, uint8_t index) noexcept
{
    if (length < 5 || movie[body] != kActionConstantPool || readU16(movie, body + 1) + size_t{ 3 } > length)
    {
        return std::nullopt;
    }
    const size_t end   = body + 3 + readU16(movie, body + 1);
    const size_t count = readU16(movie, body + 3);
    size_t       at    = body + 5;
    for (size_t i = 0; i < count && at < end; ++i)
    {
        const auto* terminator = static_cast<const uint8_t*>(std::memchr(movie.data() + at, 0, end - at));
        if (!terminator)
        {
            return std::nullopt;
        }
        const size_t size = static_cast<size_t>(terminator - (movie.data() + at));
        if (i == index)
        {
            return std::string_view(reinterpret_cast<const char*>(movie.data() + at), size);
        }
        at += size + 1;
    }
    return std::nullopt;
}

std::optional<std::string_view> poolStringAt(std::span<const uint8_t> movie, size_t pos, size_t end, size_t place, uint8_t index, int depth) noexcept
{
    while (pos < end)
    {
        const auto tag = readTag(movie, pos);
        if (!tag || tag->body + tag->length > end)
        {
            return std::nullopt;
        }
        if (place >= tag->body && place < tag->body + tag->length)
        {
            if (tag->code == kTagAction)
            {
                return poolEntry(movie, tag->body, tag->length, index);
            }
            return tag->code == kTagSprite && depth < kMaxSpriteDepth && tag->length >= 4
                       ? poolStringAt(movie, tag->body + 4, tag->body + tag->length, place, index, depth + 1)
                       : std::nullopt;
        }
        if (tag->code == kTagEnd)
        {
            break;
        }
        pos = tag->body + tag->length;
    }
    return std::nullopt;
}

// The compares back from "16" must test every retail number "1" to "15": the
// real lookup, not a shorter chain ending the same way. The compare for "0" has
// no push of register 0 before it.
bool hasRetailNumberChain(std::span<const uint8_t> movie, size_t sixteenAt) noexcept
{
    const size_t start = 8 + rectBytes(movie[8]) + 4;
    uint32_t     seen  = 0;
    for (size_t at = sixteenAt; at >= kCompareSize;)
    {
        at -= kCompareSize;
        const auto compare = lookupCompareAt(movie, at);
        const auto text    = compare ? poolStringAt(movie, start, movie.size(), at, compare->constant, 0) : std::nullopt;
        if (!text)
        {
            break;
        }
        const bool digits = !text->empty() && text->size() <= 2 && std::all_of(text->begin(), text->end(), [](char c)
                                                                               {
                                                                                   return c >= '0' && c <= '9';
                                                                               });
        if (digits && (text->size() == 1 || (*text)[0] != '0'))
        {
            const unsigned number = text->size() == 1 ? static_cast<unsigned>((*text)[0] - '0') : static_cast<unsigned>(((*text)[0] - '0') * 10 + ((*text)[1] - '0'));
            seen |= number <= 15 ? 1u << number : 0u;
        }
    }
    return (seen & 0xFFFE) == 0xFFFE;
}

enum class LookupKind
{
    Thumbnail,
    Portrait,
    Lobby
};

uint32_t patchLookupChain(std::span<uint8_t> movie, const std::optional<ThumbnailLookup>& lookup, LookupKind kind) noexcept
{
    constexpr size_t kChainTailSize = kCompareSize + kCompareSize + kCompareSize + kJumpSize;
    // The chain ends with the barbarian name II, equals-17 and equals-minus-1
    // compares, and a jump, each to the fallback store 15 bytes after the
    // barbarian store. The compare before it tests "16".
    if (!lookup || movie.size() < 9 || lookup->at < kCompareSize + kCompareSize)
    {
        return 0;
    }
    const size_t barbarianStore = lookup->at;
    const size_t fallbackStore  = barbarianStore + kStoreConstant.size() + kJumpSize;
    size_t       returnAt       = fallbackStore + kStoreConstant.size();
    if (kind == LookupKind::Lobby)
    {
        // Both staging layouts use the selection portrait canvas. Reuse England's
        // position stores, leaving the fallback placement for Random alone.
        if (barbarianStore < kHighPlaceSpan || returnAt + 22 > movie.size())
            return 0;
        const size_t place    = barbarianStore - kHighPlaceSpan;
        auto         position = kHighPlace;
        // The staging movie uses different constant-pool indices for x and y.
        position[4]  = movie[returnAt + 4];
        position[15] = movie[returnAt + 15];
        if (std::memcmp(movie.data() + place, position.data(), position.size()) != 0 ||
            barbarianStore + readU16(movie, barbarianStore - 2) != returnAt + 22)
            return 0;
        returnAt = place;
    }
    std::optional<size_t> barbarianCompare;
    for (size_t at = kCompareSize; at + kChainTailSize <= movie.size(); ++at)
    {
        const auto compare = lookupCompareAt(movie, at);
        if (compare && compare->constant == lookup->constant && compare->target == barbarianStore)
        {
            if (barbarianCompare)
            {
                return 0;
            }
            barbarianCompare = at;
        }
    }
    if (!barbarianCompare)
    {
        return 0;
    }
    const size_t at         = *barbarianCompare;
    const size_t chainStart = at + kCompareSize;
    const auto   sixteen    = lookupCompareAt(movie, at - kCompareSize);
    const auto   first      = lookupCompareAt(movie, chainStart);
    const auto   second     = lookupCompareAt(movie, chainStart + kCompareSize);
    const size_t jumpAt     = chainStart + 2 * kCompareSize;
    if (!sixteen || sixteen->target != barbarianStore || !first || first->target != fallbackStore || !second || second->target != fallbackStore ||
        jumpAt + kJumpSize > movie.size() || movie[jumpAt] != 0x99 || readU16(movie, jumpAt + 1) != 2 ||
        static_cast<size_t>(static_cast<int64_t>(jumpAt + kJumpSize) + static_cast<int16_t>(readU16(movie, jumpAt + 3))) != fallbackStore)
    {
        return 0;
    }
    const auto barbarianName = poolStringAt(movie, 8 + rectBytes(movie[8]) + 4, movie.size(), at, lookup->constant, 0);
    const auto sixteenName   = poolStringAt(movie, 8 + rectBytes(movie[8]) + 4, movie.size(), at, sixteen->constant, 0);
    if (barbarianName != "barbarian" || sixteenName != "16" || (kind != LookupKind::Thumbnail && !hasRetailNumberChain(movie, at - kCompareSize)))
    {
        return 0;
    }

    // The two compares and the jump, 31 bytes, become: return register 0 when it
    // sorts above "16", else go to the fallback.
    //   push r0, "16"; string greater; not, not, not; if -> fallback
    //   push r0; store register 1; pop; jump -> return
    std::array<uint8_t, kCompareSize * 2 + kJumpSize> patch{};
    size_t                                            put  = 0;
    const auto                                        emit = [&](std::initializer_list<uint8_t> bytes)
    {
        for (const uint8_t byte : bytes)
        {
            patch[put++] = byte;
        }
    };
    const auto relative = [&](size_t from, size_t to)
    {
        return static_cast<int64_t>(to) - static_cast<int64_t>(from);
    };
    const size_t base = chainStart;
    emit({ 0x96, 0x04, 0x00, 0x04, 0x00, 0x08, sixteen->constant, 0x68, 0x12, 0x12, 0x12 });
    const int64_t ifOffset = relative(base + put + kIfSize, fallbackStore);
    emit({ 0x9D, 0x02, 0x00, static_cast<uint8_t>(ifOffset), static_cast<uint8_t>(ifOffset >> 8) });
    emit({ 0x96, 0x02, 0x00, 0x04, 0x00, 0x87, 0x01, 0x00, 0x01, 0x17 });
    const int64_t jumpOffset = relative(base + put + kJumpSize, returnAt);
    emit({ 0x99, 0x02, 0x00, static_cast<uint8_t>(jumpOffset), static_cast<uint8_t>(jumpOffset >> 8) });
    if (put != patch.size() || ifOffset != static_cast<int16_t>(ifOffset) || jumpOffset != static_cast<int16_t>(jumpOffset))
    {
        return 0;
    }
    std::memcpy(movie.data() + chainStart, patch.data(), patch.size());
    return 1;
}

} // namespace

uint32_t PatchLeaderThumbnailMovie(std::span<uint8_t> movie) noexcept
{
    return patchLookupChain(movie, findThumbnailLookup(movie), LookupKind::Thumbnail);
}

uint32_t PatchLeaderPortraitMovie(std::span<uint8_t> movie) noexcept
{
    return patchLookupChain(movie, findPositionedLookup(movie), LookupKind::Portrait);
}

uint32_t PatchLobbyPortraitMovie(std::span<uint8_t> movie) noexcept
{
    return patchLookupChain(movie, findPositionedLookup(movie), LookupKind::Lobby);
}

int32_t StandInCivilization(int32_t civilization) noexcept
{
    return IsCustomCivilization(civilization) ? kStandInCivilization : civilization;
}

bool ShouldAssignLocalHuman(uint32_t humanMask, bool networkGame) noexcept
{
    return !networkGame && humanMask == kLocalHumanMask;
}

size_t EligibleAiCivilizations(const AiDraw& draw, std::array<int32_t, kCustomCivilizationCount>& eligible) noexcept
{
    const auto slotCount = static_cast<int32_t>(draw.slots.size());
    const auto isHuman   = [&draw](int32_t player)
    {
        return player < 32 && ((draw.humanMask >> player) & 1u) != 0;
    };
    if (draw.humanMask == 0 || draw.networkGame || draw.scenario || draw.player < 0 || draw.player >= slotCount || draw.player == draw.barbarianPlayer || isHuman(draw.player))
    {
        return 0;
    }
    size_t count = 0;
    for (size_t slot = 0; slot < std::min(draw.loadedCount, eligible.size()); ++slot)
    {
        const int32_t id    = SlotCivilization(slot);
        bool          taken = id == draw.chosenHuman;
        for (int32_t player = 0; player < slotCount && !taken; ++player)
        {
            taken = draw.slots[static_cast<size_t>(player)] == id && (player < draw.player || isHuman(player));
        }
        if (!taken)
        {
            eligible[count++] = id;
        }
    }
    return count;
}

std::optional<int32_t> ChooseAiCivilization(int32_t mode, uint32_t lcgState, std::span<const int32_t> eligible) noexcept
{
    if (eligible.empty())
    {
        return std::nullopt;
    }
    if (mode == kAiEvery)
    {
        return eligible.front();
    }
    if (mode != kAiDraw)
    {
        return std::nullopt;
    }
    // The upper half of the state: the low bits of this generator repeat quickly.
    const uint32_t draw = (lcgState >> 16) % (16 + static_cast<uint32_t>(eligible.size()));
    return draw >= 16 ? std::optional<int32_t>(eligible[draw - 16]) : std::nullopt;
}

std::optional<int32_t> AiCivilizationFor(int32_t mode, const AiDraw& draw, uint32_t lcgState) noexcept
{
    std::array<int32_t, kCustomCivilizationCount> eligible{};
    const size_t                                  count = EligibleAiCivilizations(draw, eligible);
    return ChooseAiCivilization(mode, lcgState, std::span<const int32_t>(eligible.data(), count));
}

std::optional<int32_t> HumanRandomCivilization(const HumanRandomDraw& draw, uint32_t lcgState, uint32_t drawCount) noexcept
{
    if (draw.networkGame || draw.scenario)
    {
        return std::nullopt;
    }
    const auto isTaken = [&draw](int32_t civilization)
    {
        return std::find(draw.taken.begin(), draw.taken.end(), civilization) != draw.taken.end();
    };
    size_t offered = 0;
    for (const int32_t civilization : draw.pool)
    {
        offered += isTaken(civilization) ? 0 : 1;
    }
    std::array<int32_t, kCustomCivilizationCount> custom{};
    size_t                                        customCount = 0;
    for (size_t slot = 0; slot < std::min(draw.loadedCount, custom.size()); ++slot)
    {
        if (!isTaken(SlotCivilization(slot)))
        {
            custom[customCount++] = SlotCivilization(slot);
        }
    }
    if (offered == 0 || customCount == 0)
    {
        return std::nullopt;
    }
    // The game may reduce the state to a few values; the draw counter varies it.
    uint32_t mixed = lcgState ^ (drawCount * 0x9E3779B1u);
    mixed ^= mixed >> 16;
    mixed *= 0x85EBCA6Bu;
    mixed ^= mixed >> 13;
    mixed *= 0xC2B2AE35u;
    mixed ^= mixed >> 16;
    const uint32_t pick = mixed % static_cast<uint32_t>(offered + customCount);
    return pick >= offered ? std::optional<int32_t>(custom[pick - offered]) : std::nullopt;
}

namespace
{

std::atomic<int32_t>  g_selectionRow{ -1 };
std::atomic<uint32_t> g_nextSelectionScreen{ 1 };

} // namespace

int32_t SelectionSlotIndex(std::string_view path) noexcept
{
    const size_t digits = path.find_last_not_of("0123456789") + 1;
    if (digits == path.size() || path.size() - digits > 3 || !path.substr(0, digits).ends_with(kSelectionSlotName))
    {
        return -1;
    }
    int32_t index = 0;
    for (const char digit : path.substr(digits))
    {
        index = index * 10 + (digit - '0');
    }
    return index;
}

namespace
{

std::atomic<bool> g_selectionMoviePatched{ false };

}

void SetSelectionMoviePatched() noexcept
{
    g_selectionMoviePatched.store(true);
}

bool SelectionMoviePatched() noexcept
{
    return g_selectionMoviePatched.load();
}

namespace
{

struct SelectionBlocks
{
    std::array<uint32_t, kSelectionBlockCount> rows{};
    uint32_t                                   colour = 0;
};

SelectionBlocks& blocks()
{
    static SelectionBlocks storage;
    return storage;
}

} // namespace

uint32_t SelectionRowBlock(size_t index) noexcept
{
    return index < kSelectionBlockCount ? blocks().rows[index] : 0;
}

uint32_t SelectionColourBlock() noexcept
{
    return blocks().colour;
}

SelectionRowChoice MapSelectionRow(int32_t row, int32_t first, size_t count) noexcept
{
    if (first < 0 || count == 0)
    {
        return { row, -1 };
    }
    const int64_t offset = int64_t{ row } - first;
    if (offset >= 0 && offset < static_cast<int64_t>(count))
    {
        return { first, static_cast<int32_t>(offset) };
    }
    return { offset == static_cast<int64_t>(count) ? first : row, -1 };
}

void SetSelectionRow(int32_t row) noexcept
{
    // Only a published set of rows consumes an art key. Clears and skipped
    // builders leave the next key available for the next successful send.
    if (row >= 0)
    {
        g_nextSelectionScreen.fetch_add(1, std::memory_order_relaxed);
    }
    g_selectionRow.store(row, std::memory_order_relaxed);
}

uint32_t NextSelectionScreen() noexcept
{
    return g_nextSelectionScreen.load(std::memory_order_relaxed);
}

int32_t SelectionRow() noexcept
{
    return g_selectionRow.load(std::memory_order_relaxed);
}

bool ShouldSkipWinHistory(int32_t civilization) noexcept
{
    return civilization >= kFirstUnrecordedCivilization;
}

} // namespace rerevved::custom_civilization_probe

namespace
{

namespace probe = rerevved::custom_civilization_probe;

// Keeps the guards on after a later setting change.
std::atomic<bool> g_assigned{ false };

bool guardsActive()
{
    return probe::Enabled() || g_assigned.load(std::memory_order_relaxed);
}

bool claimFirstHit(std::atomic<bool>& seen)
{
    return !seen.exchange(true, std::memory_order_relaxed);
}

// Zeroed guest block with the custom era ability rows in the middle, so a
// reader with a small base offset reads zeros around them.
uint32_t eraRowAddress()
{
    constexpr uint32_t           kRows      = static_cast<uint32_t>(probe::kCustomCivilizationCount);
    constexpr uint32_t           kRowAt     = 16;
    constexpr uint32_t           kBlockSize = kRowAt + kRows * probe::kEraAbilityRowSize + 16;
    static std::atomic<uint32_t> row{ 0 };
    uint32_t                     address = row.load();
    if (address != 0)
    {
        return address;
    }
    auto*          memory = REX_KERNEL_STATE() ? REX_KERNEL_MEMORY() : nullptr;
    const uint32_t block  = memory ? memory->SystemHeapAlloc(kBlockSize) : 0;
    if (block == 0)
    {
        static std::atomic<bool> warned{ false };
        if (!warned.exchange(true))
        {
            REXLOG_WARN("Custom civilization probe: no guest memory for the era ability rows, civilizations {} to {} read row {}", probe::kFirstCustomCivilization, probe::kFirstCustomCivilization + probe::kCustomCivilizationCount - 1, probe::kAliasCivilization);
        }
        return 0;
    }
    auto* bytes = memory->TranslateVirtual<uint8_t*>(block);
    std::memset(bytes, 0, kBlockSize);
    for (uint32_t slot = 0; slot < kRows; ++slot)
    {
        for (uint32_t era = 0; era < rerevved::custom_civilization::kEraCount; ++era)
        {
            rex::memory::store_and_swap<uint32_t>(bytes + kRowAt + slot * probe::kEraAbilityRowSize + era * 4,
                                                  static_cast<uint32_t>(probe::kProbeAbilityBase) + slot * rerevved::custom_civilization::kEraCount + era);
        }
    }
    uint32_t expected = 0;
    // A racing second block is left allocated; both hold the same row.
    return row.compare_exchange_strong(expected, block + kRowAt) ? block + kRowAt : expected;
}

void aliasIndex(PPCRegister& index, uint32_t stride, uint32_t site, std::atomic<bool>& seen)
{
    if (!guardsActive())
    {
        return;
    }
    const uint32_t row = index.u32 / stride;
    if (stride == probe::kEraAbilityRowSize && probe::IsCustomCivilization(static_cast<int32_t>(row)))
    {
        const uint32_t own = probe::EraRowIndex(index.u32, eraRowAddress());
        if (own != index.u32)
        {
            index.u64 = own;
            if (claimFirstHit(seen))
            {
                REXLOG_INFO("Custom civilization probe: site 0x{:08X} read the era abilities of civilization {}", site, row);
            }
            return;
        }
    }
    const uint32_t aliased = probe::AliasRowIndex(index.u32, stride);
    if (aliased == index.u32)
    {
        return;
    }
    index.u64 = aliased;
    if (claimFirstHit(seen))
    {
        REXLOG_INFO("Custom civilization probe: site 0x{:08X} read row {} as row {}", site, row, probe::kAliasCivilization);
    }
}

void standIn(PPCRegister& civilization, uint32_t site, std::atomic<bool>& seen)
{
    if (!guardsActive())
    {
        return;
    }
    const int32_t      actual                = civilization.s32;
    const int32_t      shown                 = probe::StandInCivilization(actual);
    constexpr uint32_t kGreetingSelectorSite = 0x82D81F08;
    if (site == kGreetingSelectorSite)
    {
        probe::NoteGreetingCivilization(actual);
    }
    if (shown == actual)
    {
        return;
    }
    civilization.s64 = shown;
    if (claimFirstHit(seen))
    {
        REXLOG_INFO("Custom civilization probe: site 0x{:08X} showed civilization {} as {}", site, actual, shown);
    }
}

void raiseCount(PPCRegister& count, uint32_t site, std::atomic<bool>& seen)
{
    // Always on: a name file with custom rows must fit whatever is loaded.
    const int32_t raised = probe::RaisedNameTableCount(count.s32);
    if (raised == count.s32)
    {
        return;
    }
    if (claimFirstHit(seen))
    {
        REXLOG_INFO("Custom civilization probe: site 0x{:08X} raised name table count {} to {}", site, count.s32, raised);
    }
    count.s64 = raised;
}

bool skipWinHistory(PPCRegister& civilization, uint32_t site, std::atomic<bool>& seen)
{
    if (!guardsActive() || !probe::ShouldSkipWinHistory(civilization.s32))
    {
        return false;
    }
    if (claimFirstHit(seen))
    {
        REXLOG_INFO("Custom civilization probe: site 0x{:08X} skipped win history for civilization {}", site, civilization.s32);
    }
    return true;
}

} // namespace

#define CUSTOM_CIVILIZATION_PROBE_DEFINE_ALIAS(address, stride) \
    void CivProbeAlias##address(PPCRegister& index)             \
    {                                                           \
        static std::atomic<bool> seen{ false };                 \
        aliasIndex(index, stride, 0x##address, seen);           \
    }
#define CUSTOM_CIVILIZATION_PROBE_DEFINE_NAME_COUNT(address) \
    void CivProbeNameCount##address(PPCRegister& count)      \
    {                                                        \
        static std::atomic<bool> seen{ false };              \
        raiseCount(count, 0x##address, seen);                \
    }
#define CUSTOM_CIVILIZATION_PROBE_DEFINE_STANDIN(address)    \
    void CivProbeStandIn##address(PPCRegister& civilization) \
    {                                                        \
        static std::atomic<bool> seen{ false };              \
        standIn(civilization, 0x##address, seen);            \
    }
#define CUSTOM_CIVILIZATION_PROBE_DEFINE_SKIP(address)              \
    bool CivProbeSkipWinHistory##address(PPCRegister& civilization) \
    {                                                               \
        static std::atomic<bool> seen{ false };                     \
        return skipWinHistory(civilization, 0x##address, seen);     \
    }

CUSTOM_CIVILIZATION_PROBE_ALIAS_SITES(CUSTOM_CIVILIZATION_PROBE_DEFINE_ALIAS)
CUSTOM_CIVILIZATION_PROBE_NAME_COUNT_SITES(CUSTOM_CIVILIZATION_PROBE_DEFINE_NAME_COUNT)
CUSTOM_CIVILIZATION_PROBE_STANDIN_SITES(CUSTOM_CIVILIZATION_PROBE_DEFINE_STANDIN)
CUSTOM_CIVILIZATION_PROBE_SKIP_SITES(CUSTOM_CIVILIZATION_PROBE_DEFINE_SKIP)

void CivProbeUnitNameCount(PPCRegister& count)
{
    static std::atomic<bool> seen{ false };
    const int32_t            raised = probe::RaisedUnitNameCount(count.s32);
    if (raised == count.s32)
    {
        return;
    }
    if (claimFirstHit(seen))
    {
        REXLOG_INFO("Custom civilization probe: site 0x82CFD310 raised unit name count {} to {}", count.s32, raised);
    }
    count.s64 = raised;
}

// A numbered diplomacy thumbnail can satisfy the request before the fallback runs.
std::atomic<int32_t> g_portraitPending{ 0 };

void CivProbeDiplomacyPanel(PPCRegister& civilization)
{
    if (guardsActive())
    {
        g_portraitPending.store(probe::IsCustomCivilization(civilization.s32) ? civilization.s32 : 0);
    }
}

void rerevved::custom_civilization_probe::NoteSmallPortraitServed(size_t slot) noexcept
{
    int32_t expected = SlotCivilization(slot);
    g_portraitPending.compare_exchange_strong(expected, 0);
}

void CivProbeRedirectPortrait(PPCRegister& requestedName)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!guardsActive() || !memory || requestedName.u32 == 0)
    {
        return;
    }
    const auto* text   = memory->TranslateVirtual<const char*>(requestedName.u32);
    size_t      length = 0;
    while (length < probe::kPortraitNameBufferSize && text[length] != 0)
    {
        ++length;
    }
    if (!probe::IsProbePortraitFile(std::string_view(text, length)))
    {
        return;
    }
    const int32_t pending = g_portraitPending.exchange(0);
    if (!probe::IsCustomCivilization(pending))
    {
        return;
    }
    static std::array<std::atomic<uint32_t>, rerevved::custom_civilization::kMaxCustomCivilizations> standInNames{};
    const auto                                                                                       slot = static_cast<size_t>(pending - probe::kFirstCustomCivilization);
    uint32_t                                                                                         name = standInNames[slot].load();
    if (name == 0)
    {
        name = memory->SystemHeapAlloc(probe::kPortraitNameBufferSize);
        if (name == 0)
        {
            return;
        }
        const std::string standIn = probe::LeaderPortraitName(slot, false);
        auto*             out     = memory->TranslateVirtual<char*>(name);
        std::memcpy(out, standIn.data(), standIn.size());
        out[standIn.size()] = 0;
        standInNames[slot].store(name);
        REXLOG_INFO("Custom civilization probe: portrait {} loads as {}", probe::kProbePortraitFileName, standIn);
    }
    requestedName.u64 = name;
}

bool rerevved::custom_civilization_probe::SelectionRowAllowed()
{
    auto* memory = REX_KERNEL_MEMORY();
    return Enabled() && memory && *memory->TranslateVirtual<uint8_t*>(rerevved::ai_civilizations::kNetworkGameByte) == 0;
}

bool rerevved::custom_civilization_probe::SelectionRowsReady()
{
    auto*        memory = REX_KERNEL_MEMORY();
    const size_t count  = custom_civilization::LoadedCount();
    if (!memory || !SelectionMoviePatched() || count == 0 || count > custom_civilization::kMaxCustomCivilizations)
    {
        return false;
    }
    for (size_t slot = 0; slot < count; ++slot)
    {
        const auto* definition = custom_civilization::Find(SlotCivilization(slot));
        if (!definition)
        {
            return false;
        }
        uint32_t need = kSelectionPathSize + kSelectionVectorSize + kSelectionRowStrings * 4;
        for (const std::string& text : BuildSelectionRow(*definition, slot))
        {
            need += static_cast<uint32_t>(text.size()) + 1;
        }
        if (need > kSelectionRowBlockSize)
        {
            return false;
        }
    }
    const auto ensure = [memory](uint32_t& block, uint32_t size)
    {
        if (block == 0)
        {
            block = memory->SystemHeapAlloc(size);
        }
        return block != 0;
    };
    for (size_t slot = 0; slot < count; ++slot)
    {
        if (!ensure(blocks().rows[slot], kSelectionRowBlockSize))
        {
            return false;
        }
    }
    return ensure(blocks().rows[kSelectionBlockCount - 1], kSelectionRowBlockSize) &&
           ensure(blocks().colour, kSelectionVectorSize + (kSelectionMaxColourRows + custom_civilization::kMaxCustomCivilizations) * 4);
}

std::atomic<int32_t> g_chosenCivilization{ 0 };
// The open selection screen made a leader figure entity for each custom row.
std::atomic<bool> g_figureRows{ false };

void CivProbeSelectCount(PPCRegister& count)
{
    if (!g_figureRows.load() && probe::SelectionRowAllowed() && probe::SelectionRowsReady())
    {
        count.f64 += static_cast<double>(rerevved::custom_civilization::LoadedCount());
    }
}

// Custom rows and the row after them take Random's native row number.
int32_t takeSelectionRow(PPCRegister& row)
{
    const int32_t added = probe::SelectionRow();
    if (!probe::SelectionRowAllowed() || added < 0)
    {
        return -1;
    }
    const auto choice = probe::MapSelectionRow(row.s32, added, rerevved::custom_civilization::LoadedCount());
    if (choice.row != row.s32)
    {
        row.s64 = choice.row;
    }
    return choice.slot;
}

void chooseCustomCivilization(PPCRegister& civilization, int32_t id)
{
    g_chosenCivilization.store(id);
    civilization.s64 = id;
}

bool CivProbeSelectAccept(PPCRegister& row, PPCRegister& civilization)
{
    const int32_t shown = row.s32;
    const int32_t slot  = takeSelectionRow(row);
    if (slot < 0)
    {
        g_chosenCivilization.store(0);
        return false;
    }
    chooseCustomCivilization(civilization, probe::SlotCivilization(static_cast<size_t>(slot)));
    REXLOG_INFO("Custom civilization probe: selection row {} accepted as civilization {}", shown, civilization.s32);
    return true;
}

bool CivProbeSelectRandom(PPCRegister& candidate, PPCRegister& screen, PPCRegister& lcgState, PPCRegister& drawCount)
{
    if (!probe::Enabled() || probe::SelectionRow() < 0 || !probe::SelectionRowAllowed())
    {
        return false;
    }
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory || screen.u32 == 0)
    {
        return false;
    }
    const auto word = [memory](uint32_t address)
    {
        return rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(address));
    };
    const auto half = [memory](uint32_t address)
    {
        return rex::memory::load_and_swap<uint16_t>(memory->TranslateVirtual<uint8_t*>(address));
    };
    const bool scenario = half(probe::kScenarioHalfwordA) != 0 || half(probe::kScenarioHalfwordB) != 0;
    if (scenario)
    {
        return false;
    }
    const uint32_t poolAt     = word(screen.u32 + probe::kRandomPoolBegin);
    const uint32_t poolEnd    = word(screen.u32 + probe::kRandomPoolEnd);
    const uint32_t takenAt    = word(screen.u32 + probe::kRandomTakenBegin);
    const uint32_t takenEnd   = word(screen.u32 + probe::kRandomTakenEnd);
    const uint32_t poolCount  = poolEnd >= poolAt ? (poolEnd - poolAt) / 4 : probe::kRandomVectorLimit + 1;
    const uint32_t takenCount = takenEnd >= takenAt ? (takenEnd - takenAt) / probe::kRandomTakenStride : probe::kRandomVectorLimit + 1;
    if (poolAt == 0 || poolCount > probe::kRandomVectorLimit || takenCount > probe::kRandomVectorLimit || (takenCount != 0 && takenAt == 0))
    {
        return false;
    }
    std::array<int32_t, probe::kRandomVectorLimit> pool{};
    std::array<int32_t, probe::kRandomVectorLimit> taken{};
    for (uint32_t i = 0; i < poolCount; ++i)
    {
        pool[i] = static_cast<int32_t>(word(poolAt + i * 4));
    }
    for (uint32_t i = 0; i < takenCount; ++i)
    {
        taken[i] = static_cast<int32_t>(word(takenAt + i * probe::kRandomTakenStride + probe::kRandomTakenCivilizationAt));
    }
    const probe::HumanRandomDraw draw{
        false,
        scenario,
        rerevved::custom_civilization::LoadedCount(),
        std::span<const int32_t>(pool.data(), poolCount),
        std::span<const int32_t>(taken.data(), takenCount),
    };
    const auto chosen = probe::HumanRandomCivilization(draw, lcgState.u32, drawCount.u32);
    if (!chosen)
    {
        return false;
    }
    chooseCustomCivilization(candidate, *chosen);
    REXLOG_INFO("Custom civilization probe: Random drew civilization {}", *chosen);
    return true;
}

void CivProbeSelectCursor(PPCRegister& row)
{
    if (!g_figureRows.load())
    {
        takeSelectionRow(row);
    }
}

// sub_82D78B18 makes one leader figure entity per row before Random, so the
// custom rows join the count and Random moves after them.
void CivProbeSelectRows(PPCRegister& rows)
{
    // A cached diplomacy portrait can skip the file hook. The selection
    // screen needs LDR_default.dds for Random even in that case.
    g_portraitPending.store(0);
    const bool add = probe::SelectionRowAllowed() && probe::SelectionRowsReady();
    g_figureRows.store(add);
    if (add)
    {
        rows.s64 = rows.s32 + static_cast<int32_t>(rerevved::custom_civilization::LoadedCount());
        REXLOG_INFO("Custom civilization probe: selection screen made {} leader figure rows", rows.s32 - 1);
    }
}

int32_t figureSlot(int32_t row)
{
    return g_figureRows.load() ? probe::MapSelectionRow(row, probe::SelectionRow(), rerevved::custom_civilization::LoadedCount()).slot : -1;
}

// Retail rows above 15 have no figure; a custom row skips that check.
bool CivProbeFigureRow(PPCRegister& row)
{
    return figureSlot(row.s32) >= 0;
}

void CivProbeFigureCivilization(PPCRegister& civilization, PPCRegister& row)
{
    if (const int32_t slot = figureSlot(row.s32); slot >= 0)
    {
        civilization.s64 = probe::SlotCivilization(static_cast<size_t>(slot));
    }
}

void CivProbeAssignHuman()
{
    const int32_t chosen = g_chosenCivilization.load();
    if (!probe::Enabled() || chosen == 0)
    {
        return;
    }
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory)
    {
        return;
    }
    auto*      mask        = memory->TranslateVirtual<uint8_t*>(rerevved::ai_civilizations::kHumanMaskGlobal);
    const bool networkGame = *memory->TranslateVirtual<uint8_t*>(rerevved::ai_civilizations::kNetworkGameByte) != 0;
    if (!probe::ShouldAssignLocalHuman(rex::memory::load_and_swap<uint32_t>(mask), networkGame))
    {
        return;
    }
    const auto* definition = rerevved::custom_civilization::Find(chosen);
    if (!definition)
    {
        return;
    }
    g_assigned.store(true, std::memory_order_relaxed);
    rex::memory::store_and_swap<uint32_t>(
        memory->TranslateVirtual<uint8_t*>(probe::kTeamColourTable + 4 * static_cast<uint32_t>(chosen)),
        definition->colour);
    rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(probe::kLocalCivilizationWord),
                                          static_cast<uint32_t>(chosen));
    static std::atomic<bool> seen{ false };
    if (claimFirstHit(seen))
    {
        REXLOG_INFO("Custom civilization probe: new game set the local human to civilization {}", chosen);
    }
}

// The loop redraws a repeated word and enters here again.
void CivProbeAssignAi(PPCRegister& player, PPCRegister& civilization, PPCRegister& lcgState)
{
    const int32_t mode = REXCVAR_GET(custom_civilization_ai);
    if (mode == probe::kAiNever || !probe::Enabled())
    {
        return;
    }
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory)
    {
        return;
    }
    const auto word = [memory](uint32_t address)
    {
        return rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(address));
    };
    const auto half = [memory](uint32_t address)
    {
        return rex::memory::load_and_swap<uint16_t>(memory->TranslateVirtual<uint8_t*>(address));
    };
    std::array<int32_t, probe::kPlayerSlots> slots{};
    for (uint32_t slot = 0; slot < probe::kPlayerSlots; ++slot)
    {
        slots[slot] = static_cast<int32_t>(word(probe::kPlayerCivilizationArray + slot * 4));
    }
    const probe::AiDraw draw{
        player.s32,
        static_cast<int32_t>(word(rerevved::ai_civilizations::kBarbarianPlayerGlobal)),
        word(rerevved::ai_civilizations::kHumanMaskGlobal),
        *memory->TranslateVirtual<uint8_t*>(rerevved::ai_civilizations::kNetworkGameByte) != 0,
        half(probe::kScenarioHalfwordA) != 0 || half(probe::kScenarioHalfwordB) != 0,
        g_chosenCivilization.load(),
        rerevved::custom_civilization::LoadedCount(),
        slots,
    };
    const auto  chosen     = probe::AiCivilizationFor(mode, draw, lcgState.u32);
    const auto* definition = chosen ? rerevved::custom_civilization::Find(*chosen) : nullptr;
    if (!definition)
    {
        return;
    }
    g_assigned.store(true, std::memory_order_relaxed);
    rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(probe::kTeamColourTable + 4 * static_cast<uint32_t>(*chosen)),
                                          definition->colour);
    civilization.s64 = *chosen;
    REXLOG_INFO("Custom civilization probe: new game gave player {} civilization {}", draw.player, *chosen);
}
