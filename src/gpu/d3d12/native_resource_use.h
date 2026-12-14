#pragma once

#include <cstdint>

namespace rerevved::gpu
{

enum class NativeTextureUse : std::uint8_t
{
    Common,
    ColorTarget,
    DepthWrite,
    // Sampled by any shader stage.
    ShaderRead,
    // Sampled by pixel shaders only.
    PixelShaderRead,
    CopySource,
    CopyDestination,
    Present,
};

enum class NativeBufferUse : std::uint8_t
{
    VertexConstant,
    Index,
    CopySource,
    CopyDestination,
};

} // namespace rerevved::gpu
