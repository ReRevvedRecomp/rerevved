#pragma once

#include "gpu/d3d12/native_copy_recorder.h"
#include "gpu/d3d12/native_texture_desc.h"

#include <cstdint>
#include <vector>

namespace rerevved::gpu
{

// layout.width/height round the mip up to whole blocks as D3D12 reports; mipWidth/mipHeight are the
// real size, which Vulkan image copies require. They differ for a compressed mip smaller than a block.
struct NativeTextureFootprint
{
    NativeCopyLayout layout;
    std::uint32_t    mipWidth = 0, mipHeight = 0;
    std::uint32_t    rows = 0, rowBytes = 0;
};

// Subresource index is mip + slice * mipLevels. Later footprints start at the next 512-byte multiple of their
// distance from baseOffset; D3D12 copies use unaligned bases only with the unrestricted copy pitch.
// totalBytes excludes padding past the last row. A refusal name leaves out and totalBytes unspecified.
const char* NativeTextureFootprints(const NativeTextureDesc& desc, std::uint32_t first, std::uint32_t count, std::uint64_t baseOffset, std::vector<NativeTextureFootprint>& out, std::uint64_t& totalBytes);

const char* NativeTextureFootprintOf(const NativeTextureDesc& desc, std::uint32_t subresource, std::uint64_t baseOffset, NativeTextureFootprint& out);

std::uint32_t NativeTextureMaxMips(std::uint32_t width, std::uint32_t height) noexcept;

} // namespace rerevved::gpu
