#pragma once

#include <chrono>
#include <cstdint>
#include <limits>

namespace rerevved::gpu
{

inline constexpr std::uint64_t kNativeGpuTimelineLost = std::numeric_limits<std::uint64_t>::max();

class NativeGpuTimeline
{
public:
    virtual ~NativeGpuTimeline() = default;

    // The highest value the GPU has completed; kNativeGpuTimelineLost after
    // device loss.
    virtual std::uint64_t Completed() const = 0;

    // Waits until Completed reaches value or the deadline passes and returns
    // Completed. Device loss ends the wait with kNativeGpuTimelineLost.
    virtual std::uint64_t Wait(std::uint64_t value, std::chrono::steady_clock::time_point deadline) const = 0;
};

} // namespace rerevved::gpu
