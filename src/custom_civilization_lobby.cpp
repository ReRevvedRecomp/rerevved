#include "custom_civilization_lobby.h"
#include "custom_civilization_probe.h"

#include <algorithm>
#include <atomic>

namespace rerevved::custom_civilization_lobby
{

namespace
{

std::atomic<bool> g_stagingMoviePatched{ false };

constexpr int32_t kFirstCustom = custom_civilization::kFirstCustomCivilization;

void putWord(std::vector<uint8_t>& bytes, size_t at, uint32_t value)
{
    for (size_t byte = 0; byte < 4; ++byte)
    {
        bytes[at + byte] = static_cast<uint8_t>(value >> (24 - 8 * byte));
    }
}

} // namespace

uint32_t PatchStagingMovie(std::span<uint8_t> bytes)
{
    // Both the retail and expanded lobby can be the first movie loaded.
    // A second pass over the same bytes must preserve the successful patch.
    const auto changed = custom_civilization_probe::PatchLeaderPortraitMovie(bytes);
    if (changed != 0)
        SetStagingMoviePatched(true);
    return changed;
}

void SetStagingMoviePatched(bool patched) noexcept
{
    g_stagingMoviePatched.store(patched, std::memory_order_relaxed);
}

bool StagingMoviePatched() noexcept
{
    return g_stagingMoviePatched.load(std::memory_order_relaxed);
}

int32_t NextChoice(int32_t current, int32_t retailNext, size_t loaded) noexcept
{
    if (loaded == 0 || loaded > custom_civilization::kMaxCustomCivilizations)
    {
        return retailNext;
    }
    const int32_t last = kFirstCustom + static_cast<int32_t>(loaded) - 1;
    if (current == kRetailLeaders - 1)
    {
        return kFirstCustom;
    }
    if (current >= kFirstCustom && current <= last)
    {
        return current == last ? kRandomChoice : current + 1;
    }
    return retailNext;
}

int32_t PreviousChoice(int32_t current, int32_t retailPrevious, size_t loaded) noexcept
{
    if (loaded == 0 || loaded > custom_civilization::kMaxCustomCivilizations)
    {
        return retailPrevious;
    }
    const int32_t last = kFirstCustom + static_cast<int32_t>(loaded) - 1;
    if (current == kRandomChoice)
    {
        return last;
    }
    if (current == kFirstCustom)
    {
        return kRetailLeaders - 1;
    }
    if (current > kFirstCustom && current <= last)
    {
        return current - 1;
    }
    return retailPrevious;
}

int32_t AcceptedPeerChoice(int32_t value, size_t loaded) noexcept
{
    const size_t offered = std::min(loaded, custom_civilization::kMaxCustomCivilizations);
    const bool   custom  = value >= kFirstCustom && static_cast<size_t>(value - kFirstCustom) < offered;
    return value == kRandomChoice || (value >= 0 && value < kRetailLeaders) || custom ? value : kRandomChoice;
}

size_t HeldCustomCivilizations(const GameStart& start, std::array<int32_t, custom_civilization::kMaxCustomCivilizations>& ids) noexcept
{
    if (!start.networkGame || start.humanMask == 0)
    {
        return 0;
    }
    const size_t offered = std::min(start.loaded, ids.size());
    size_t       count   = 0;
    for (size_t slot = 0; slot < offered; ++slot)
    {
        const int32_t id   = kFirstCustom + static_cast<int32_t>(slot);
        bool          held = false;
        for (size_t player = 0; player < start.slots.size() && !held; ++player)
        {
            const bool human = player < 32 && ((start.humanMask >> player) & 1u) != 0;
            held             = human && start.slots[player] == id;
        }
        if (held)
        {
            ids[count++] = id;
        }
    }
    return count;
}

size_t RandomPoolIndex(size_t total, uint32_t player, double draw) noexcept
{
    if (total == 0)
    {
        return 0;
    }
    const double scaled = draw >= 0.0 ? draw * static_cast<double>(total) : 0.0;
    const size_t step   = scaled < static_cast<double>(total) ? static_cast<size_t>(scaled) : total - 1;
    return (kRandomPlayerStride * static_cast<size_t>(player) + step) % total;
}

std::optional<int32_t> ResolveRandom(const RandomDraw& random) noexcept
{
    if (!random.networkGame || random.scenario || random.pool.empty())
    {
        return std::nullopt;
    }
    const size_t count = std::min(random.loaded, custom_civilization::kMaxCustomCivilizations);
    if (count == 0)
    {
        return std::nullopt;
    }
    const size_t at = RandomPoolIndex(random.pool.size() + count, random.player, random.draw);
    return at < random.pool.size() ? random.pool[at] : kFirstCustom + static_cast<int32_t>(at - random.pool.size());
}

std::string RowText(const custom_civilization::Definition& definition)
{
    return "The " + definition.civilization;
}

std::vector<uint8_t> GuestStringImage(uint32_t address, std::string_view text)
{
    std::vector<uint8_t> bytes(GuestStringSize(text.size()), 0);
    putWord(bytes, kStringCellOffset, address + kStringCharsOffset);
    putWord(bytes, kStringRepOffset + 4, 1);
    putWord(bytes, kStringRepOffset + 8, static_cast<uint32_t>(text.size()) + 1);
    putWord(bytes, kStringRepOffset + 12, static_cast<uint32_t>(text.size()));
    std::ranges::copy(text, bytes.begin() + kStringCharsOffset);
    return bytes;
}

} // namespace rerevved::custom_civilization_lobby

namespace
{

size_t offeredCount()
{
    return rerevved::custom_civilization_lobby::StagingMoviePatched() ? rerevved::custom_civilization::LoadedCount() : 0;
}

} // namespace

void CivLobbyNextChoice(PPCRegister& choice, PPCRegister& candidate)
{
    if (const size_t loaded = offeredCount(); loaded != 0)
    {
        candidate.s64 = rerevved::custom_civilization_lobby::NextChoice(choice.s32, candidate.s32, loaded);
    }
}

void CivLobbyPreviousChoice(PPCRegister& choice, PPCRegister& candidate)
{
    if (const size_t loaded = offeredCount(); loaded != 0)
    {
        candidate.s64 = rerevved::custom_civilization_lobby::PreviousChoice(choice.s32, candidate.s32, loaded);
    }
}
