#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <vector>

namespace rerevved::naval_air_rank
{

struct Rule
{
    uint32_t structSize;
    char     providerId[64];
    char     ruleId[64];
    // Bit 0 ships, bit 1 planes; 0 normalizes to both.
    int32_t classMask;
    int32_t reserved[5];
};

constexpr int32_t kClassShip  = 1;
constexpr int32_t kClassPlane = 2;
constexpr int32_t kClassAll   = kClassShip | kClassPlane;

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

bool                                IsEnabled() noexcept;
uint32_t                            EnabledClasses() noexcept;
size_t                              RuleCount();
int32_t                             NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;
std::unique_lock<std::shared_mutex> AcquirePublicationLock();
int32_t                             BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void                                CommitCandidate(std::vector<Rule>& candidate) noexcept;
void                                ResetForTests();

// ICBM (27) also carries a rank-blocking definition bit and stays native.
bool RankEligibleType(int32_t type) noexcept;

uint32_t ClassMaskOfType(int32_t type) noexcept;

uint32_t RankGateFlags(uint32_t classes, int32_t type, uint32_t nativeFlags) noexcept;

// The updater never ends an action whose clip the model lacks.
int32_t PromotionClip(uint32_t classes, int32_t action, int32_t type, int32_t clip) noexcept;

} // namespace rerevved::naval_air_rank
