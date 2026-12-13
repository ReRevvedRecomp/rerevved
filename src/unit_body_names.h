#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <game_ids.h>

namespace rerevved::unit_body_names
{

inline constexpr size_t kMaximumNameLength = 63;

// One unit identity loads the named body manifest in place of the game's own.
struct Rule
{
    uint32_t structSize;
    char     providerId[64];
    char     ruleId[64];
    int32_t  identity;
    char     body[kMaximumNameLength + 1];
    int32_t  reserved[6];
};

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

// A body manifest name is ASCII letters, digits and underscores followed by ".xml".
bool IsBodyNameValid(std::string_view name);

// Returns the body manifest a rule names for the unit, or an empty string to keep the game's own.
// A Crossbow Archer without a rule for its identity takes the crossbow_archer_unit body.
std::string SelectBodyName(CivilizationId civilization, UnitTypeId unitType);

size_t                              RuleCount();
int32_t                             NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;
std::unique_lock<std::shared_mutex> AcquirePublicationLock();
// Two rules naming different bodies for one identity conflict.
int32_t BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void    CommitCandidate(std::vector<Rule>& candidate) noexcept;
void    ResetForTests();

} // namespace rerevved::unit_body_names
