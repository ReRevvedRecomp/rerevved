#pragma once

// Lua rules for custom civilizations (IDs 17 to 19), applying only to the slot
// whose loaded package they name.

#include "custom_civilization_definition.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <vector>

namespace rerevved::civilization_bonus
{

enum class Kind : int32_t
{
    StartingBuilding = 1,
    TerrainYield,
    BuildingCost,
    UnitScalar,
    Technology
};

constexpr int32_t kComponentFood       = 0;
constexpr int32_t kComponentProduction = 1;
constexpr int32_t kPropertyDefense     = 1;
constexpr int32_t kPropertyAttack      = 2;
constexpr int32_t kOperationAdd        = 1;

constexpr int32_t kMinValue           = 1;
constexpr int32_t kMaxValue           = 10;
constexpr int32_t kMinPercentageDelta = -90;
constexpr int32_t kMaxPercentageDelta = -1;

// One bit per building in the city word.
constexpr int32_t kBuildingBits = 32;

// `target` is a guest number. Fields a kind does not use are zero.
struct Rule
{
    uint32_t structSize;
    char     providerId[64];
    char     ruleId[64];
    char     civilization[64];
    Kind     kind;
    int32_t  unlockEra;
    int32_t  target;
    int32_t  attribute;
    int32_t  operation;
    int32_t  value;
    int32_t  reserved[4];
};

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

bool IsPackageId(std::string_view id) noexcept;

// An era below Ancient counts as Ancient.
bool EraReaches(int32_t era, int32_t unlockEra) noexcept;

size_t                              RuleCount();
int32_t                             NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;
std::unique_lock<std::shared_mutex> AcquirePublicationLock();
// The caller holds the publication lock until CommitCandidate or the bundle ends.
int32_t BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void    CommitCandidate(std::vector<Rule>& candidate) noexcept;
void    ResetForTests();

// Slot order; ids past kMaxCustomCivilizations are ignored. A failure to resolve
// leaves every record inert.
void SetLoadedPackages(std::span<const std::string_view> packageIds) noexcept;

// Immutable: hooks read it without locks or allocation.
struct Live
{
    struct Entry
    {
        int32_t unlockEra;
        int32_t target;
        int32_t attribute;
        int32_t value;
    };

    std::vector<int32_t> startingBuildings;
    std::vector<Entry>   yields;
    std::vector<Entry>   costs;
    std::vector<Entry>   scalars;
    std::vector<Entry>   technologies;

    // Wraps like the guest's word.
    int32_t TerrainYield(int32_t era, int32_t terrain, int32_t component, int32_t value) const noexcept;
    // The summed discount is capped at kMinPercentageDelta and truncates toward zero.
    int32_t BuildingCost(int32_t era, int32_t building, int32_t cost) const noexcept;
    int32_t UnitScalar(int32_t era, int32_t unit, int32_t property, int32_t value) const noexcept;
};

// Never null.
std::shared_ptr<const Live> Current(size_t slot) noexcept;

} // namespace rerevved::civilization_bonus
