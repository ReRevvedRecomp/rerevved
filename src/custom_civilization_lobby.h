#pragma once

// Lobby (GFX_StagingScreen) choice order: Random (-1), retail 0 to 15, then the
// loaded custom IDs. Barbarian (16) is never a choice.

#include "custom_civilization_definition.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/ppc.h>

namespace rerevved::custom_civilization_lobby
{

constexpr int32_t kRetailLeaders = 16;
constexpr int32_t kRandomChoice  = -1;

// `retailNext` is the guest's own answer. It stands unless `current` is the last
// retail leader or a custom ID.
int32_t NextChoice(int32_t current, int32_t retailNext, size_t loaded) noexcept;

int32_t PreviousChoice(int32_t current, int32_t retailPrevious, size_t loaded) noexcept;

// A peer's value outside the choice list, Barbarian included, becomes Random.
int32_t AcceptedPeerChoice(int32_t value, size_t loaded) noexcept;

// `humanMask` is rebuilt from session membership by the setup wait loop.
struct GameStart
{
    bool                     networkGame;
    uint32_t                 humanMask;
    size_t                   loaded;
    std::span<const int32_t> slots;
};

// Custom IDs held by humans, whose colour rows every peer installs at game start.
// A mask of 0 yields none: a stale slot word is not evidence of a human.
size_t HeldCustomCivilizations(const GameStart& start, std::array<int32_t, custom_civilization::kMaxCustomCivilizations>& ids) noexcept;

// Random in a network game (sub_82D7ED10) draws identically on every peer from
// the host seed. Like retail, a Random human may take another human's choice.
constexpr uint32_t kRandomPlayerStride = 5;

struct RandomDraw
{
    bool                     networkGame;
    bool                     scenario;
    size_t                   loaded;
    uint32_t                 player;
    std::span<const int32_t> pool; // retail leaders only
    double                   draw; // 0 up to 1
};

// The guest's formula: (stride * player + floor(draw * total)) mod total.
size_t RandomPoolIndex(size_t total, uint32_t player, double draw) noexcept;

// Reuses the guest's draw, so the draw sequence never changes.
std::optional<int32_t> ResolveRandom(const RandomDraw& random) noexcept;

// Custom choices are offered only once the staging movie can draw their portraits.
uint32_t PatchStagingMovie(std::span<uint8_t> bytes);
void     SetStagingMoviePatched(bool patched) noexcept;
bool     StagingMoviePatched() noexcept;

std::string RowText(const custom_civilization::Definition& definition);

// Guest string block: a cell holding the characters' address, then a string rep
// (flag +4 nonzero so the guest never frees it, capacity +8, length +12, text +16).
constexpr uint32_t kStringCellOffset  = 0;
constexpr uint32_t kStringRepOffset   = 16;
constexpr uint32_t kStringCharsOffset = kStringRepOffset + 16;

constexpr uint32_t GuestStringSize(size_t length) noexcept
{
    return kStringCharsOffset + static_cast<uint32_t>(length) + 1;
}

std::vector<uint8_t> GuestStringImage(uint32_t address, std::string_view text);

} // namespace rerevved::custom_civilization_lobby

void CivLobbyNextChoice(PPCRegister& previous, PPCRegister& candidate);
void CivLobbyPreviousChoice(PPCRegister& previous, PPCRegister& candidate);
void CivLobbyRowText(PPCRegister& stackPointer, PPCRegister& cell);
void CivLobbyGuardChoice(PPCRegister& message);
void CivLobbyGuardSetupChoice(PPCRegister& message);
bool CivLobbyDescription(PPCRegister& civilization, PPCRegister& output);
void CivLobbySetup();
void CivLobbyRandomChoice(PPCRegister& stackPointer, PPCRegister& pick, PPCRegister& player, PPCRegister& poolBegin, PPCRegister& poolCount, PPCRegister& draw);
