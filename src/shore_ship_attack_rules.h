#pragma once

#include "naval_city_attack_rules.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <vector>

namespace rerevved::shore_ship_attack
{

using World = naval_city_attack::World;

struct Rule
{
    uint32_t structSize;
    char     providerId[64];
    char     ruleId[64];
    // Bit n selects native UnitType n.
    uint32_t unitMask;
    int32_t  reserved[5];
};

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

constexpr uint32_t kSupportedUnitMask = (1u << 6) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) |
                                        (1u << 13) | (1u << 14) | (1u << 15) | (1u << 16) | (1u << 17) | (1u << 18);

constexpr uint32_t kNotLandFlags = 0x6;

bool                                IsEnabled() noexcept;
uint32_t                            EffectiveUnitMask() noexcept;
size_t                              RuleCount();
int32_t                             NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;
std::unique_lock<std::shared_mutex> AcquirePublicationLock();
int32_t                             BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void                                CommitCandidate(std::vector<Rule>& candidate) noexcept;
void                                ResetForTests();

bool UnitSelected(uint32_t mask, int32_t type) noexcept;

int32_t GateResult(World& world, uint32_t unitOffset, int32_t x, int32_t y, int32_t nativeResult);

// The native attack check refuses a ship defender for a land attacker.
bool AllowsShipTarget(World& world, uint32_t attackerOffset, uint32_t defenderOffset);

// Any defender at sea counts: the native chooser can pick a passenger over its ship.
bool    FrameHalvesAttacker(World& world, uint32_t frame);
int32_t HalveWeightedAttack(int32_t weighted) noexcept;
bool    AppendHalvingLine(World& world, uint32_t frame);

bool SkipAdvance(World& world, uint32_t frame, uint32_t attackerOffset);

} // namespace rerevved::shore_ship_attack
