#pragma once

#include "naval_air_rank_rules.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <vector>

namespace rerevved::building_veteran
{

struct Rule
{
    uint32_t structSize;
    char     providerId[64];
    char     ruleId[64];
    // Bit n selects the city building word bit n, the building with item ID 100 + n.
    uint32_t buildingMask;
    int32_t  classMask;
    int32_t  reserved[4];
};

constexpr int32_t kClassShip  = naval_air_rank::kClassShip;
constexpr int32_t kClassPlane = naval_air_rank::kClassPlane;

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

constexpr int32_t kVeteranRank = 2;

constexpr uint32_t kHarborBit             = 1u << 13;
constexpr uint32_t kSupportedBuildingMask = kHarborBit;

struct Masks
{
    uint32_t ship;
    uint32_t plane;
};

bool                                IsEnabled() noexcept;
Masks                               EffectiveMasks() noexcept;
size_t                              RuleCount();
int32_t                             NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;
std::unique_lock<std::shared_mutex> AcquirePublicationLock();
int32_t                             BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void                                CommitCandidate(std::vector<Rule>& candidate) noexcept;
void                                ResetForTests();

int32_t VeteranRank(Masks masks, int32_t type, uint32_t buildingWord, int32_t nativeRank) noexcept;

} // namespace rerevved::building_veteran
