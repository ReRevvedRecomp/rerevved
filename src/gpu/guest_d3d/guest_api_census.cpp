#include "guest_api_census.h"

#include <mutex>

namespace rerevved::gpu::guest_d3d
{

std::atomic<bool>                           guestApiCensusEnabled{ false };
std::array<LeanCounter, kGuestApiRoleCount> guestApiCensusCalls{};

void EnableGuestApiCensus(bool enabled) noexcept
{
    guestApiCensusEnabled.store(enabled, std::memory_order_relaxed);
}

GuestApiCounts TakeGuestApiCounts() noexcept
{
    static std::mutex     drain;
    const std::lock_guard lock(drain);
    GuestApiCounts        counts{};
    for (std::size_t role = 0; role < kGuestApiRoleCount; ++role)
        counts[role] = guestApiCensusCalls[role].Drain();
    return counts;
}

std::vector<std::string> SampleTagNames()
{
    std::vector<std::string> names{ "none" };
    for (const auto name : kGuestApiRoleNames)
        names.emplace_back(name);
    names.emplace_back("draw_build");
    return names;
}

std::string FormatGuestApiCounts(const GuestApiCounts& counts)
{
    std::string fields;
    for (std::size_t role = 0; role < kGuestApiRoleCount; ++role)
    {
        if (!counts[role])
            continue;
        fields += " api_";
        fields += kGuestApiRoleNames[role];
        fields += '=';
        fields += std::to_string(counts[role]);
    }
    return fields;
}

} // namespace rerevved::gpu::guest_d3d
