#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace rerevved::gpu::guest_d3d
{

// native_shadow_race_probe, a developer measurement that changes no served byte and no control flow: slotted hits
// compare captured shadow words across the unlocked resolved-texture query and count changes, and draw hooks count
// draws that arrive on a thread other than the one that first used the device.
extern std::atomic<bool> shadowRaceProbeOn;

inline bool ShadowRaceProbeOn() noexcept
{
    return shadowRaceProbeOn.load(std::memory_order_relaxed);
}

void SetShadowRaceProbe(bool on) noexcept;

// A word that belongs to more than one class counts in each.
enum class ShadowRaceClass : std::uint8_t
{
    Constants,
    Masks,
    Clip,
    Key,
    Fetch,
    Header,
    Count
};
inline constexpr std::size_t kShadowRaceClassCount = static_cast<std::size_t>(ShadowRaceClass::Count);

struct ShadowRaceChange
{
    bool          changed = false;
    std::uint32_t offset = 0, before = 0, after = 0;
};

void NoteShadowRaceProbe(const std::array<ShadowRaceChange, kShadowRaceClassCount>& found) noexcept;

enum class ShadowRaceHook : std::uint8_t
{
    Chain,
    Lane
};

// A draw root arrived for device `graphics`: the thread that first used the device owns it, and a draw on any
// other thread is counted.
void NoteShadowRaceDraw(std::uint32_t graphics, ShadowRaceHook hook) noexcept;

struct ShadowRaceCounts
{
    std::uint64_t                                    probed = 0;
    std::array<std::uint64_t, kShadowRaceClassCount> changed{};
    std::array<std::uint64_t, 2>                     draws{}, otherThread{};
    std::uint64_t                                    devices = 0;
};

ShadowRaceCounts SnapshotShadowRaceCounts() noexcept;
void             ResetShadowRaceProbe() noexcept;
std::string      FormatShadowRaceCounts(const ShadowRaceCounts& counts);

} // namespace rerevved::gpu::guest_d3d
