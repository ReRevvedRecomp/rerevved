#include "ai_civilizations.h"
#include "button_icons.h"
#include "custom_civilization_lobby.h"
#include "custom_civilization_probe.h"
#include "gameplay_fixes.h"
#include "gfx_movie_rows.h"
#include "human_limit.h"
#include "keyboard_icons.h"
#include "main_menu_logo_asset.h"
#include "place_badges.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace
{

constexpr uint32_t    kLengthPrefixSize  = sizeof(uint32_t);
thread_local uint32_t logoGuestBuffer    = 0;
thread_local bool     logoOverrideLogged = false;

thread_local std::array<uint32_t, rerevved::custom_civilization::kMaxCustomCivilizations> probeIconBuffers{};

// Each keyboard prompt image keeps its own buffer: all payloads stay live.
struct KeyboardServe
{
    uint32_t buffer = 0;
    bool     logged = false;
};

thread_local std::array<KeyboardServe, rerevved::keyboard_icons::kPreparedCount> keyboardServes;

// Longest requested name read from the guest; covers a movie name with a path.
constexpr uint32_t kMaxRequestedNameLength = 127;

// Each patched movie, badge image and movie guest name is written once and kept
// for the process.
struct ServedAsset
{
    std::mutex lock;
    uint32_t   buffer = 0;
    uint32_t   name   = 0;
    bool       logged = false;
};

std::array<ServedAsset, rerevved::gfx_movie_rows::kRowsMovies>                                        rowsMovies;
std::array<ServedAsset, rerevved::gfx_movie_rows::kPromptMovies>                                      promptMovies;
std::array<ServedAsset, rerevved::place_badges::kLastPlace - rerevved::place_badges::kFirstPlace + 1> badges;

bool isGuestRangeAccessible(rex::memory::Memory* memory,
                            uint32_t             address,
                            uint32_t             size,
                            bool                 writable)
{
    if (!memory || size == 0 ||
        address > std::numeric_limits<uint32_t>::max() - (size - 1))
    {
        return false;
    }

    const uint32_t endAddress = address + size - 1;
    auto*          heap       = memory->LookupHeap(address);
    if (!heap || memory->LookupHeap(endAddress) != heap)
    {
        return false;
    }

    const uint32_t access = static_cast<uint32_t>(
        heap->QueryRangeAccess(address, endAddress));
    constexpr uint32_t kRead = static_cast<uint32_t>(
        rex::memory::PageAccess::kReadOnly);
    constexpr uint32_t kWrite = static_cast<uint32_t>(
        rex::memory::PageAccess::kReadWrite);
    return writable ? (access & kWrite) == kWrite : (access & kRead) != 0;
}

void writeBigEndianU32(uint8_t* destination, uint32_t value)
{
    destination[0] = static_cast<uint8_t>(value >> 24);
    destination[1] = static_cast<uint8_t>(value >> 16);
    destination[2] = static_cast<uint8_t>(value >> 8);
    destination[3] = static_cast<uint8_t>(value);
}

// Check pages separately so short names before unmapped pages remain readable.
template <size_t Span>
bool readGuestFileName(rex::memory::Memory* memory,
                       uint32_t             address,
                       char (&out)[Span],
                       size_t& length)
{
    constexpr uint32_t kPage = 0x1000;
    constexpr uint32_t kSpan = static_cast<uint32_t>(Span);
    for (uint32_t done = 0; done < kSpan;)
    {
        const uint32_t at    = address + done;
        const uint32_t chunk = std::min<uint32_t>(kPage - (at & (kPage - 1)), kSpan - done);
        if (!isGuestRangeAccessible(memory, at, chunk, false))
        {
            return false;
        }
        const auto* text = memory->TranslateVirtual<const char*>(at);
        for (uint32_t i = 0; i < chunk; ++i)
        {
            if (text[i] == 0)
            {
                length = done + i;
                return true;
            }
            out[done + i] = text[i];
        }
        done += chunk;
    }
    return false;
}

// Points r11 and SP+84 at the data after a buffer's length prefix.
void publishServedPointer(rex::memory::Memory* memory,
                          PPCRegister&         stackPointer,
                          PPCRegister&         returnedDataPointer,
                          uint32_t             guestBuffer)
{
    returnedDataPointer.u64 = guestBuffer + kLengthPrefixSize;
    rex::memory::store_and_swap<uint32_t>(
        memory->TranslateVirtual<uint8_t*>(stackPointer.u32 + 84),
        returnedDataPointer.u32);
}

bool copyGuestPayload(rex::memory::Memory* memory, std::span<const uint8_t> data, uint32_t& guestBuffer)
{
    const uint32_t allocationSize =
        kLengthPrefixSize + static_cast<uint32_t>(data.size());
    if (guestBuffer == 0)
    {
        guestBuffer = memory->SystemHeapAlloc(allocationSize);
        if (guestBuffer == 0)
        {
            return false;
        }
    }
    if (!isGuestRangeAccessible(memory,
                                guestBuffer,
                                allocationSize,
                                true))
    {
        guestBuffer = 0;
        return false;
    }

    auto* destination = memory->TranslateVirtual<uint8_t*>(guestBuffer);
    writeBigEndianU32(destination, static_cast<uint32_t>(data.size()));
    std::memcpy(destination + kLengthPrefixSize, data.data(), data.size());
    return true;
}

// Length-prefixed (big-endian) copy into process-lifetime guestBuffer; failure preserves registers and retail data.
bool serveGuestPayload(rex::memory::Memory*     memory,
                       PPCRegister&             stackPointer,
                       PPCRegister&             returnedDataPointer,
                       std::span<const uint8_t> data,
                       uint32_t&                guestBuffer)
{
    if (stackPointer.u32 > std::numeric_limits<uint32_t>::max() - 84 ||
        !isGuestRangeAccessible(
            memory, stackPointer.u32 + 84, sizeof(uint32_t), true))
    {
        return false;
    }

    if (!copyGuestPayload(memory, data, guestBuffer))
    {
        return false;
    }
    publishServedPointer(memory, stackPointer, returnedDataPointer, guestBuffer);
    return true;
}

bool servePrepared(rex::memory::Memory*                      memory,
                   PPCRegister&                              stackPointer,
                   PPCRegister&                              returnedDataPointer,
                   const rerevved::gfx_movie_rows::Prepared& prepared,
                   ServedAsset&                              rows,
                   std::string_view                          name,
                   bool                                      announce = false)
{
    std::lock_guard guard(rows.lock);
    if (prepared.bytes.empty())
    {
        if (!rows.logged)
        {
            REXLOG_WARN("GfxMovieRows: {} unavailable ({})", name, prepared.reason);
            rows.logged = true;
        }
        return false;
    }
    if (rows.buffer != 0)
    {
        if (stackPointer.u32 > std::numeric_limits<uint32_t>::max() - 84 ||
            !isGuestRangeAccessible(memory, stackPointer.u32 + 84, sizeof(uint32_t), true))
        {
            return false;
        }
        publishServedPointer(memory, stackPointer, returnedDataPointer, rows.buffer);
        return true;
    }
    if (!serveGuestPayload(memory, stackPointer, returnedDataPointer, prepared.bytes, rows.buffer))
    {
        return false;
    }
    if (!rows.logged)
    {
        if (announce)
        {
            REXLOG_INFO("GfxMovieRows: served {} ({} bytes)", name, prepared.bytes.size());
        }
        else
        {
            REXLOG_DEBUG("GfxMovieRows: served {} ({} bytes)", name, prepared.bytes.size());
        }
        rows.logged = true;
    }
    return true;
}

// Expanded games run 7 or 8 players with the barbarian in the last slot. Retail
// layouts, including two-player setups (count 2, barbarian -1), keep the retail movies.
bool isExpandedLayout(rex::memory::Memory* memory)
{
    constexpr uint32_t kCount     = rerevved::ai_civilizations::kPlayerCountGlobal;
    constexpr uint32_t kBarbarian = rerevved::ai_civilizations::kBarbarianPlayerGlobal;
    if (!isGuestRangeAccessible(memory, kCount, sizeof(uint32_t), false) ||
        !isGuestRangeAccessible(memory, kBarbarian, sizeof(uint32_t), false))
    {
        return false;
    }
    const auto count = static_cast<int32_t>(
        rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<const uint8_t*>(kCount)));
    const auto barbarian = static_cast<int32_t>(
        rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual<const uint8_t*>(kBarbarian)));
    return (count == 7 || count == 8) && barbarian == count - 1;
}

// The lobby screen is built before its rows are known, so it follows the session's human limit.
bool isExpandedLobby(rex::memory::Memory* memory)
{
    namespace human = rerevved::human_limit;
    if (!isGuestRangeAccessible(memory, human::kSessionGlobal, sizeof(uint32_t), false))
    {
        return false;
    }
    const uint32_t session = rex::memory::load_and_swap<uint32_t>(
        memory->TranslateVirtual<const uint8_t*>(human::kSessionGlobal));
    constexpr uint32_t kFieldsSize = human::kGameTypeOffset + sizeof(uint32_t);
    if (session == 0 || session > std::numeric_limits<uint32_t>::max() - kFieldsSize ||
        !isGuestRangeAccessible(memory, session, kFieldsSize, false))
    {
        return false;
    }
    const auto* object = memory->TranslateVirtual<const uint8_t*>(session);
    const auto  mode   = rex::memory::load_and_swap<uint32_t>(object + human::kModeOffset);
    const auto  type   = rex::memory::load_and_swap<uint32_t>(object + human::kGameTypeOffset);
    return human::HumanLimit(mode, type) > human::kNativeLimit && human::LobbyRows() > human::kNativeLimit;
}

// Prepared rows and prompt copies bypass the retail load the probe patches.
void patchServedThumbnails(rex::memory::Memory* memory, const PPCRegister& returnedDataPointer, std::string_view name)
{
    namespace probe = rerevved::custom_civilization_probe;
    if (!probe::Enabled() || returnedDataPointer.u32 < kLengthPrefixSize ||
        !isGuestRangeAccessible(memory, returnedDataPointer.u32 - kLengthPrefixSize, kLengthPrefixSize, false))
    {
        return;
    }
    auto*          data = memory->TranslateVirtual<uint8_t*>(returnedDataPointer.u32);
    const uint32_t size = rex::memory::load_and_swap<uint32_t>(data - kLengthPrefixSize);
    if (size == 0 || !isGuestRangeAccessible(memory, returnedDataPointer.u32, size, true))
    {
        return;
    }
    const std::span<uint8_t> movie(data, size);
    const auto               thumbnails = probe::PatchLeaderThumbnailMovie(movie);
    const auto               portraits  = rerevved::gfx_movie_rows::FindRowsMovie(name) == rerevved::gfx_movie_rows::Movie::StagingScreen
                                              ? rerevved::custom_civilization_lobby::PatchStagingMovie(movie)
                                              : probe::PatchLeaderPortraitMovie(movie);
    if (thumbnails + portraits != 0)
    {
        REXLOG_INFO("Custom civilization probe: leader portrait movie {} patched as served", name);
    }
}

std::once_flag selectionReady;
uint32_t       selectionBuffer = 0;
uint32_t       selectionSize   = 0;
ServedAsset    iconMovie;

bool serveProbeFile(rex::memory::Memory* memory,
                    PPCRegister&         stackPointer,
                    PPCRegister&         returnedDataPointer,
                    uint32_t             nameAddress)
{
    namespace probe = rerevved::custom_civilization_probe;
    char   name[probe::kMovieNameBufferSize];
    size_t length = 0;
    if (!readGuestFileName(memory, nameAddress, name, length))
    {
        return false;
    }
    if (const auto portrait = probe::LeaderPortraitFile(std::string_view(name, length)))
    {
        static std::array<std::array<uint32_t, 2>, rerevved::custom_civilization::kMaxCustomCivilizations> buffers{};
        const auto*                                                                                        definition = rerevved::custom_civilization::Find(probe::SlotCivilization(portrait->slot));
        const std::span<const uint8_t>                                                                     data       = !definition       ? std::span<const uint8_t>{}
                                                                                                                        : portrait->large ? std::span<const uint8_t>(definition->leaderLarge)
                                                                                                                                          : std::span<const uint8_t>(definition->leaderSmall);
        if (!data.empty() && serveGuestPayload(memory, stackPointer, returnedDataPointer, data, buffers[portrait->slot][portrait->large ? 1 : 0]))
        {
            if (!portrait->large)
            {
                probe::NoteSmallPortraitServed(portrait->slot);
            }
            REXLOG_INFO("Custom civilization probe: served portrait {}", std::string_view(name, length));
        }
        else if (definition)
        {
            REXLOG_WARN("Custom civilization probe: failed to serve portrait {}", std::string_view(name, length));
        }
        return true;
    }
    const probe::ProbeMovie kind = probe::ProbeMovieFromName(std::string_view(name, length));
    if (kind == probe::ProbeMovie::SelectionCopy || kind == probe::ProbeMovie::IconCopy)
    {
        if (!probe::SelectionMoviePatched())
        {
            return false;
        }
        std::lock_guard guard(iconMovie.lock);
        const bool      selection = kind == probe::ProbeMovie::SelectionCopy;
        auto            buffer    = selection ? selectionBuffer : iconMovie.buffer;
        if (!buffer || stackPointer.u32 > std::numeric_limits<uint32_t>::max() - 84 ||
            !isGuestRangeAccessible(memory, stackPointer.u32 + 84, sizeof(uint32_t), true))
        {
            return false;
        }
        if (selection && iconMovie.buffer)
        {
            // The guest file retains the payload address. Keep published copies
            // immutable and bound storage by reusing the last screen digit.
            static std::array<uint32_t, probe::kFlagCopyCount> copies{};
            std::string_view                                   stem(name, length);
            stem.remove_prefix(stem.find_last_of("/\\") + 1);
            stem               = stem.substr(0, stem.find_last_of('.'));
            const size_t index = stem.back() - '0';
            auto&        copy  = copies[index];
            if (!copy)
            {
                const auto*          source = memory->TranslateVirtual<const uint8_t*>(selectionBuffer + kLengthPrefixSize);
                std::vector<uint8_t> movie(source, source + selectionSize);
                if (!probe::RefreshSelectionIcon(movie, index) || !copyGuestPayload(memory, movie, copy))
                {
                    REXLOG_WARN("Custom civilization probe: retained original selection icon URL");
                }
            }
            if (copy)
            {
                buffer = copy;
            }
        }
        publishServedPointer(memory, stackPointer, returnedDataPointer, buffer);
        REXLOG_INFO("Custom civilization probe: served {} copy {}", selection ? "selection" : "icon", std::string_view(name, length));
        return true;
    }
    if (kind == probe::ProbeMovie::None || returnedDataPointer.u32 < kLengthPrefixSize ||
        !isGuestRangeAccessible(memory, returnedDataPointer.u32 - kLengthPrefixSize, kLengthPrefixSize, false))
    {
        return false;
    }
    auto*          data = memory->TranslateVirtual<uint8_t*>(returnedDataPointer.u32);
    const uint32_t size = rex::memory::load_and_swap<uint32_t>(data - kLengthPrefixSize);
    if (size == 0 || !isGuestRangeAccessible(memory, returnedDataPointer.u32, size, true))
    {
        return false;
    }
    if (kind == probe::ProbeMovie::Selection)
    {
        const uint32_t changed = probe::PatchSelectionMovie(std::span<uint8_t>(data, size));
        if (changed != 0)
        {
            std::call_once(selectionReady, [memory, data, size]
                           {
                               selectionSize = size;
                               if (!copyGuestPayload(memory, std::span<const uint8_t>(data, size), selectionBuffer))
                               {
                                   REXLOG_WARN("Custom civilization probe: selection copy unavailable, retaining original name");
                               }
                           });
            probe::SetSelectionMoviePatched();
        }
        REXLOG_INFO("Custom civilization probe: selection movie {} changed in {} places", std::string_view(name, length), changed);
        return true;
    }
    if (kind == probe::ProbeMovie::LeaderThumbnail)
    {
        const std::span<uint8_t> movie(data, size);
        const uint32_t           changed = probe::PatchLeaderThumbnailMovie(movie) + probe::PatchLeaderPortraitMovie(movie);
        REXLOG_INFO("Custom civilization probe: leader portrait movie {} changed in {} places", std::string_view(name, length), changed);
        return false;
    }
    if (kind == probe::ProbeMovie::Staging)
    {
        const uint32_t changed = rerevved::custom_civilization_lobby::PatchStagingMovie(std::span<uint8_t>(data, size));
        REXLOG_INFO("Custom civilization probe: lobby movie {} changed in {} places", std::string_view(name, length), changed);
        return false;
    }
    std::lock_guard            guard(iconMovie.lock);
    const std::vector<uint8_t> patched = probe::PatchIconMovie(std::span<const uint8_t>(data, size), rerevved::custom_civilization::LoadedCount());
    if (patched.empty() || !serveGuestPayload(memory, stackPointer, returnedDataPointer, patched, iconMovie.buffer))
    {
        REXLOG_WARN("Custom civilization probe: icon movie {} not patched", std::string_view(name, length));
        return true;
    }
    REXLOG_INFO("Custom civilization probe: icon movie {} patched, {} to {} bytes", std::string_view(name, length), size, patched.size());
    return true;
}

} // namespace

// The movie loader copies the name into its own string before opening it.
void rerevved::custom_civilization_probe::UseSelectionMovieCopy(PPCRegister& movieName)
{
    auto*  memory = REX_KERNEL_MEMORY();
    char   original[kMovieNameBufferSize];
    size_t length = 0;
    if (!memory || !readGuestFileName(memory, movieName.u32, original, length))
    {
        return;
    }
    const auto requested = std::string_view(original, length);
    REXLOG_DEBUG("Custom civilization probe: movie constructor requested {}", requested);
    if (!SelectionMoviePatched() || !selectionBuffer)
    {
        return;
    }
    const auto name = SelectionMovieCopyName(requested, NextSelectionScreen());
    if (name.empty())
    {
        return;
    }
    thread_local uint32_t address = 0;
    if (!address)
    {
        address = memory->SystemHeapAlloc(kMovieNameBufferSize);
    }
    if (address && isGuestRangeAccessible(memory, address, kMovieNameBufferSize, true))
    {
        std::memcpy(memory->TranslateVirtual<char*>(address), name.c_str(), name.size() + 1);
        movieName.u64 = address;
        REXLOG_INFO("Custom civilization probe: reopening selection as {}", name);
    }
}

// r30 is the requested name; a match replaces the data pointer in r11 and SP+84.
void ApplyAssetFileOverride(PPCRegister& stackPointer,
                            PPCRegister& returnedDataPointer,
                            PPCRegister& requestedName)
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory || stackPointer.u32 == 0 || requestedName.u32 == 0)
    {
        return;
    }

    const bool isLogo =
        isGuestRangeAccessible(memory,
                               requestedName.u32,
                               static_cast<uint32_t>(
                                   rerevved::main_menu_logo::kGuestFileName.size() + 1),
                               false) &&
        std::memcmp(memory->TranslateVirtual<const char*>(requestedName.u32),
                    rerevved::main_menu_logo::kGuestFileName.data(),
                    rerevved::main_menu_logo::kGuestFileName.size() + 1) == 0;
    if (!isLogo)
    {
        // Bare prompt names ignore case.
        char   name[kMaxRequestedNameLength + 1];
        size_t length   = 0;
        namespace probe = rerevved::custom_civilization_probe;
        if (probe::Enabled() && serveProbeFile(memory, stackPointer, returnedDataPointer, requestedName.u32))
        {
            return;
        }
        if (!readGuestFileName(memory, requestedName.u32, name, length))
        {
            return;
        }
        if (const auto slot = probe::Enabled() ? probe::IconFileSlot(std::string_view(name, length)) : std::nullopt)
        {
            const auto* definition = rerevved::custom_civilization::Find(probe::SlotCivilization(*slot));
            if (definition && serveGuestPayload(memory, stackPointer, returnedDataPointer, definition->icon, probeIconBuffers[*slot]))
            {
                REXLOG_INFO("Custom civilization probe: served the icon as {}", std::string_view(name, length));
            }
            else if (definition)
            {
                REXLOG_WARN("Custom civilization probe: failed to serve icon {}", std::string_view(name, length));
            }
            return;
        }
        const std::string_view             fileName(name, length);
        rerevved::keyboard_icons::Prepared icon;
        if (const auto movie = rerevved::gfx_movie_rows::FindRowsMovie(fileName))
        {
            if (servePrepared(memory,
                              stackPointer,
                              returnedDataPointer,
                              rerevved::gfx_movie_rows::PreparedMovie(*movie),
                              rowsMovies[static_cast<size_t>(*movie)],
                              rerevved::gfx_movie_rows::RowsMovieName(*movie)))
            {
                patchServedThumbnails(memory, returnedDataPointer, fileName);
            }
            return;
        }
        if (const auto prompt = rerevved::gfx_movie_rows::FindPromptMovie(fileName))
        {
            if (rerevved::button_icons::ActiveFamily() == rerevved::button_icons::Family::kKeyboard &&
                servePrepared(memory,
                              stackPointer,
                              returnedDataPointer,
                              rerevved::gfx_movie_rows::PreparedPromptMovie(*prompt),
                              promptMovies[static_cast<size_t>(*prompt)],
                              rerevved::gfx_movie_rows::PromptMovieName(*prompt),
                              true))
            {
                patchServedThumbnails(memory, returnedDataPointer, fileName);
            }
            return;
        }
        if (const auto place = rerevved::place_badges::FindBadge(fileName))
        {
            servePrepared(memory,
                          stackPointer,
                          returnedDataPointer,
                          rerevved::gfx_movie_rows::PreparedBadge(*place),
                          badges[static_cast<size_t>(*place - rerevved::place_badges::kFirstPlace)],
                          fileName);
            return;
        }
        if (!rerevved::keyboard_icons::AnyPrepared() ||
            !rerevved::keyboard_icons::TryGetPrepared(fileName, icon))
        {
            return;
        }
        KeyboardServe& serve = keyboardServes[*rerevved::keyboard_icons::FindPrepared(fileName)];
        if (serveGuestPayload(memory,
                              stackPointer,
                              returnedDataPointer,
                              *icon.payload,
                              serve.buffer) &&
            !serve.logged)
        {
            REXLOG_DEBUG("ButtonIcons: served {} as {}", fileName, icon.key);
            serve.logged = true;
        }
        return;
    }

    rerevved::main_menu_logo::Payload payload;
    if (!rerevved::main_menu_logo::TryGetPayload(payload) ||
        payload->size() != rerevved::main_menu_logo::kLogoDdsSize ||
        !serveGuestPayload(memory,
                           stackPointer,
                           returnedDataPointer,
                           *payload,
                           logoGuestBuffer))
    {
        return;
    }
    if (!logoOverrideLogged)
    {
        REXLOG_INFO("Applied main-menu logo asset override");
        logoOverrideLogged = true;
    }
}

namespace
{

// r4 is the screen's movie name; a widened game with a prepared copy asks for that copy instead.
// Returns true only when the name was replaced.
bool useRowsMovie(PPCRegister&                    movieName,
                  rerevved::gfx_movie_rows::Movie movie,
                  bool (*isExpanded)(rex::memory::Memory*))
{
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory || !isExpanded(memory))
    {
        return false;
    }
    const auto&     prepared = rerevved::gfx_movie_rows::PreparedMovie(movie);
    ServedAsset&    rows     = rowsMovies[static_cast<size_t>(movie)];
    std::lock_guard guard(rows.lock);
    if (prepared.bytes.empty())
    {
        if (!rows.logged)
        {
            REXLOG_WARN("GfxMovieRows: {} kept retail ({})", rerevved::gfx_movie_rows::RowsMovieName(movie), prepared.reason);
            rows.logged = true;
        }
        return false;
    }
    const std::string_view name = rerevved::gfx_movie_rows::RowsMovieName(movie);
    if (rows.name == 0)
    {
        const uint32_t guestName = memory->SystemHeapAlloc(static_cast<uint32_t>(name.size() + 1));
        if (guestName == 0 || !isGuestRangeAccessible(memory, guestName, static_cast<uint32_t>(name.size() + 1), true))
        {
            return false;
        }
        auto* destination = memory->TranslateVirtual<char*>(guestName);
        std::memcpy(destination, name.data(), name.size());
        destination[name.size()] = 0;
        rows.name                = guestName;
    }
    movieName.u64 = rows.name;
    return true;
}

} // namespace

void UseWinLoseRowsMovie(PPCRegister& movieName)
{
    useRowsMovie(movieName, rerevved::gfx_movie_rows::Movie::WinLoseScreen, isExpandedLayout);
}

void UseHistographRowsMovie(PPCRegister& movieName)
{
    useRowsMovie(movieName, rerevved::gfx_movie_rows::Movie::Histograph, isExpandedLayout);
}

void UseStagingRowsMovie(PPCRegister& movieName)
{
    useRowsMovie(movieName, rerevved::gfx_movie_rows::Movie::StagingScreen, isExpandedLobby);
}

void UseWhosWinningRowsMovie(PPCRegister& movieName)
{
    rerevved::gameplay_fixes::SetWhosWinningRowsServed(
        useRowsMovie(movieName, rerevved::gfx_movie_rows::Movie::WhosWinning, isExpandedLayout));
}
