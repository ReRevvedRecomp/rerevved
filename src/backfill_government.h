#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rerevved::backfill_government
{

constexpr int32_t kPlayers        = 8;
constexpr int32_t kTechnologies   = 48;
constexpr int32_t kGovernments    = 7;
constexpr int32_t kNoGovernment   = -1;
constexpr int32_t kBackfillSource = 6;
constexpr int32_t kPresentPhase   = 2;

// S16[0x82F7731C + 2 * g] is the technology that offers government g; -1 has none.
using GovernmentTechnologies = std::array<int16_t, kGovernments>;

constexpr int32_t GovernmentForTechnology(const GovernmentTechnologies& table, int32_t technology) noexcept
{
    if (technology <= 0 || technology >= kTechnologies)
    {
        return kNoGovernment;
    }
    for (int32_t government = 0; government < kGovernments; ++government)
    {
        if (table[static_cast<std::size_t>(government)] == technology)
        {
            return government;
        }
    }
    return kNoGovernment;
}

constexpr bool IsPlayer(int32_t player) noexcept
{
    return player >= 0 && player < kPlayers;
}

constexpr bool ShouldRecord(const GovernmentTechnologies& table, uint32_t humans, int32_t player, int32_t technology) noexcept
{
    return IsPlayer(player) && (humans >> player & 1) != 0 &&
           GovernmentForTechnology(table, technology) != kNoGovernment;
}

constexpr uint64_t TechnologyBit(int32_t technology) noexcept
{
    return uint64_t{ 1 } << technology;
}

// Ownership word U32[0x830EDC48 + 4 * t] holds one bit per player.
constexpr bool Owns(uint32_t ownershipWord, int32_t player) noexcept
{
    return IsPlayer(player) && (ownershipWord >> player & 1) != 0;
}

} // namespace rerevved::backfill_government
