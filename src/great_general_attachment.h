#pragma once

#include <algorithm>
#include <cstdint>

namespace rerevved
{

struct GreatGeneralUnitState
{
    int32_t  player      = -1;
    int32_t  unit        = -1;
    uint8_t  slot        = 0xFF;
    uint8_t  type        = 0;
    uint32_t flags       = 0;
    int16_t  x           = 0;
    int16_t  y           = 0;
    int16_t  carrierLink = -1;
};

bool TryPlanGreatGeneralCoordinateRepair(
    const GreatGeneralUnitState& carrier,
    const GreatGeneralUnitState& general,
    int16_t&                     repairedX,
    int16_t&                     repairedY);

// Unit pools the whole-table repair scans: the live player slots, never fewer
// than the six retail slots or more than the eight pools the guest holds.
constexpr int32_t GreatGeneralRepairPlayerCount(int32_t livePlayerCount)
{
    return std::clamp(livePlayerCount, 6, 8);
}

} // namespace rerevved
