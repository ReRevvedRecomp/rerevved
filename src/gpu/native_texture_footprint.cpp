#include "gpu/native_texture_footprint.h"

#include <algorithm>
#include <bit>
#include <limits>

namespace rerevved::gpu
{
namespace
{

constexpr std::uint64_t kRowPitchAlignment  = 256;
constexpr std::uint64_t kPlacementAlignment = 512;

struct BlockInfo
{
    std::uint32_t width = 1, height = 1, bytes = 0;
};

constexpr BlockInfo BlockOf(NativeTextureFormat format) noexcept
{
    switch (format)
    {
        case NativeTextureFormat::Rgba8:
        case NativeTextureFormat::Rg16Float:
        case NativeTextureFormat::R32Float:
        case NativeTextureFormat::Rgb10a2:
        case NativeTextureFormat::R32Uint:
        case NativeTextureFormat::Rg16Snorm:
            return { 1, 1, 4 };
        case NativeTextureFormat::R8:
            return { 1, 1, 1 };
        case NativeTextureFormat::Bc1:
            return { 4, 4, 8 };
        case NativeTextureFormat::Bc2:
        case NativeTextureFormat::Bc3:
            return { 4, 4, 16 };
        case NativeTextureFormat::Rgba16Float:
            return { 1, 1, 8 };
        case NativeTextureFormat::Depth24Stencil8:
        case NativeTextureFormat::Unknown:
            break;
    }
    return {};
}

constexpr std::uint64_t AlignUp(std::uint64_t value, std::uint64_t alignment) noexcept
{
    return (value + alignment - 1) / alignment * alignment;
}

constexpr std::uint64_t Blocks(std::uint32_t texels, std::uint32_t block) noexcept
{
    return (std::uint64_t(texels) + block - 1) / block;
}

} // namespace

std::uint32_t NativeTextureMaxMips(std::uint32_t width, std::uint32_t height) noexcept
{
    return static_cast<std::uint32_t>(std::bit_width(std::max({ width, height, 1U })));
}

const char* NativeTextureFootprints(const NativeTextureDesc& desc, std::uint32_t first, std::uint32_t count, std::uint64_t baseOffset, std::vector<NativeTextureFootprint>& out, std::uint64_t& totalBytes)
{
    out.clear();
    totalBytes = 0;
    if (desc.format == NativeTextureFormat::Depth24Stencil8)
        return "texture footprint depth plane";
    const auto block = BlockOf(desc.format);
    if (!block.bytes)
        return "texture footprint format";
    if (desc.sampleCount > 1)
        return "texture footprint multisample";
    if (!desc.width || !desc.height)
        return "texture footprint size";
    if (!desc.mipLevels || desc.mipLevels > NativeTextureMaxMips(desc.width, desc.height))
        return "texture footprint mips";
    if (!desc.arraySize)
        return "texture footprint slices";
    const std::uint32_t mips     = desc.mipLevels;
    const std::uint32_t perPlane = mips * desc.arraySize;
    if (first > perPlane || count > perPlane - first)
        return "texture footprint range";
    out.reserve(count);
    std::uint64_t end = baseOffset;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        const std::uint32_t mip    = (first + index) % mips;
        const std::uint32_t width  = std::max(desc.width >> mip, 1U);
        const std::uint32_t height = std::max(desc.height >> mip, 1U);
        // A 32-bit width times 16 bytes overflows 32 bits, so sizes are checked in 64.
        const std::uint64_t rows     = Blocks(height, block.height);
        const std::uint64_t columns  = Blocks(width, block.width);
        const std::uint64_t rowBytes = columns * block.bytes;
        const std::uint64_t pitch    = AlignUp(rowBytes, kRowPitchAlignment);
        constexpr auto      kMax32   = std::numeric_limits<std::uint32_t>::max();
        constexpr auto      kMax64   = std::numeric_limits<std::uint64_t>::max();
        if (pitch > kMax32 || columns * block.width > kMax32 || rows * block.height > kMax32)
            return "texture footprint overflow";
        std::uint64_t offset = baseOffset;
        if (index)
        {
            const std::uint64_t distance = end - baseOffset;
            if (distance > kMax64 - (kPlacementAlignment - 1) || baseOffset > kMax64 - AlignUp(distance, kPlacementAlignment))
                return "texture footprint overflow";
            offset = baseOffset + AlignUp(distance, kPlacementAlignment);
        }
        if (rows > 1 && pitch > kMax64 / (rows - 1))
            return "texture footprint overflow";
        const std::uint64_t padding = (rows - 1) * pitch;
        if (padding > kMax64 - rowBytes || offset > kMax64 - padding - rowBytes)
            return "texture footprint overflow";

        NativeTextureFootprint footprint;
        footprint.layout    = { offset, static_cast<std::uint32_t>(columns * block.width), static_cast<std::uint32_t>(rows * block.height), 1, static_cast<std::uint32_t>(pitch), desc.format };
        footprint.mipWidth  = width;
        footprint.mipHeight = height;
        footprint.rows      = static_cast<std::uint32_t>(rows);
        footprint.rowBytes  = static_cast<std::uint32_t>(rowBytes);
        out.push_back(footprint);
        end = offset + padding + rowBytes;
    }
    totalBytes = count ? end - baseOffset : 0;
    return nullptr;
}

const char* NativeTextureFootprintOf(const NativeTextureDesc& desc, std::uint32_t subresource, std::uint64_t baseOffset, NativeTextureFootprint& out)
{
    std::vector<NativeTextureFootprint> footprints;
    std::uint64_t                       total = 0;
    if (const char* refusal = NativeTextureFootprints(desc, subresource, 1, baseOffset, footprints, total))
        return refusal;
    out = footprints.front();
    return nullptr;
}

} // namespace rerevved::gpu
