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
    int32_t  reserved[6];
};

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

bool                                IsEnabled() noexcept;
size_t                              RuleCount();
int32_t                             NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;
std::unique_lock<std::shared_mutex> AcquirePublicationLock();
int32_t                             BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void                                CommitCandidate(std::vector<Rule>& candidate) noexcept;
void                                ResetForTests();

// ICBM (27) also carries a rank-blocking definition bit and stays native.
bool RankEligibleType(int32_t type) noexcept;

uint32_t RankGateFlags(bool enabled, int32_t type, uint32_t nativeFlags) noexcept;

class World
{
public:
    virtual ~World()                                              = default;
    virtual bool Read(uint32_t address, void* out, uint32_t size) = 0;
};

// True when the unit record at `unitOffset` from the unit table is an eligible
// type, so the Veteran action is not started for its model.
bool SkipsVeteranAction(World& world, uint32_t unitOffset);

} // namespace rerevved::naval_air_rank
