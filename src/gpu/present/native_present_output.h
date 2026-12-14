#pragma once

#include <cstdint>

namespace rerevved::gpu
{

inline constexpr std::uint64_t kNativePresentMaxSourceDimension = 8192;

struct NativePresentOutputShape
{
    bool          texture2D     = false;
    bool          displayFormat = false;
    std::uint32_t width         = 0;
    std::uint32_t height        = 0;
    std::uint32_t mipLevels     = 0;
    std::uint32_t arraySize     = 0;
    std::uint32_t sampleCount   = 0;
};

enum class NativePresentOutputVerdict : std::uint8_t
{
    Ok,
    Invalid,
    Incomplete,
    Lost,
};

// A removal sentinel is never a completed value; a bad shape is Invalid even on a lost device.
constexpr NativePresentOutputVerdict JudgeNativePresentOutput(const NativePresentOutputShape& shape, std::uint64_t completed, std::uint64_t value) noexcept
{
    if (value == 0 || value == UINT64_MAX || !shape.texture2D || !shape.displayFormat || shape.mipLevels != 1 || shape.arraySize != 1 || shape.sampleCount != 1 ||
        shape.width == 0 || shape.width > kNativePresentMaxSourceDimension || shape.height == 0 || shape.height > kNativePresentMaxSourceDimension)
        return NativePresentOutputVerdict::Invalid;
    if (completed == UINT64_MAX)
        return NativePresentOutputVerdict::Lost;
    return completed < value ? NativePresentOutputVerdict::Incomplete : NativePresentOutputVerdict::Ok;
}

// A Plume readback of a 4-byte-per-texel image has no row alignment: Vulkan
// takes the row length in texels, so the rows are tight. D3D12 keeps its
// 256-byte pitch in its own path.
constexpr std::uint64_t NativePresentTightReadbackBytes(std::uint32_t width, std::uint32_t height) noexcept
{
    return static_cast<std::uint64_t>(width) * height * 4U;
}

} // namespace rerevved::gpu
