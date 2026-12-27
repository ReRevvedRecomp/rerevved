#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace rerevved::gpu::guest_d3d
{

enum class SceneLaneMemo : std::uint8_t
{
    DepthView,
    DepthConsumer,
    TargetRange,
    Count,
};
inline constexpr std::size_t kSceneLaneMemoCount = static_cast<std::size_t>(SceneLaneMemo::Count);

inline constexpr std::array<std::string_view, kSceneLaneMemoCount> kSceneLaneMemoNames{ "depth_view", "depth_consumer", "target_range" };

// The counts are relaxed atomics shared by every thread.
void NoteSceneLaneMemo(SceneLaneMemo memo, bool applied) noexcept;

} // namespace rerevved::gpu::guest_d3d
