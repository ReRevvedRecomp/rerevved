#pragma once

#include "naval_city_attack_rules.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <vector>

namespace rerevved::unit_stealth
{

using World = naval_city_attack::World;

struct Rule
{
    uint32_t structSize;
    char     providerId[64];
    char     ruleId[64];
    // Bit n selects native UnitType n.
    uint32_t unitMask;
    uint32_t detectorMask;
    int32_t  movement;
    int32_t  reserved[3];
};

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

constexpr uint32_t kSupportedUnitMask = (1u << 6) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) |
                                        (1u << 13) | (1u << 14) | (1u << 15) | (1u << 16) | (1u << 17) | (1u << 18) |
                                        (1u << 19) | (1u << 23);

constexpr int32_t kMaxMovement = 3;

bool                                IsEnabled() noexcept;
uint32_t                            EffectiveUnitMask() noexcept;
uint32_t                            EffectiveDetectorMask() noexcept;
size_t                              RuleCount();
int32_t                             NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;
std::unique_lock<std::shared_mutex> AcquirePublicationLock();
int32_t                             BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void                                CommitCandidate(std::vector<Rule>& candidate) noexcept;
void                                ResetForTests();

bool UnitSelected(uint32_t mask, int32_t type) noexcept;

// The largest movement among the published rules that list the type.
int32_t MovementBonus(int32_t type) noexcept;

// `maskAddress` is the visible-to-players halfword inside a unit record. Clears the bits of
// players that do not detect a hidden unit and returns whether it wrote.
bool ApplyVisibilityMask(World& world, uint32_t maskAddress);

// True when every live unit on a tile without a city is hidden from the cursor player.
bool HidesTileFromCursor(World& world, int32_t x, int32_t y, int32_t cursorPlayer);

} // namespace rerevved::unit_stealth
