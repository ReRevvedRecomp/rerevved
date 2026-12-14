#pragma once

#include "gpu/d3d12/native_draw_replay.h"
#include "gpu/d3d12/native_graphics_pipeline_desc.h"
#include "gpu/d3d12/native_texture_desc.h"

#include <plume_render_interface_types.h>

#include <array>
#include <cstddef>

namespace rerevved::gpu
{

// Free of D3D12 headers, and equal to the Plume column of native_backend_formats.h.

inline constexpr std::array<plume::RenderFormat, 13> kNativePlumeResourceFormats{
    plume::RenderFormat::UNKNOWN,            // Unknown
    plume::RenderFormat::R8G8B8A8_UNORM,     // Rgba8
    plume::RenderFormat::R8_UNORM,           // R8
    plume::RenderFormat::BC1_UNORM,          // Bc1
    plume::RenderFormat::BC2_UNORM,          // Bc2
    plume::RenderFormat::BC3_UNORM,          // Bc3
    plume::RenderFormat::R16G16B16A16_FLOAT, // Rgba16Float
    plume::RenderFormat::R16G16_FLOAT,       // Rg16Float
    plume::RenderFormat::R32_FLOAT,          // R32Float
    plume::RenderFormat::R10G10B10A2_UNORM,  // Rgb10a2
    plume::RenderFormat::R32_UINT,           // R32Uint
    plume::RenderFormat::R16G16_SNORM,       // Rg16Snorm
    plume::RenderFormat::D24_UNORM_S8_UINT,  // Depth24Stencil8
};

inline constexpr std::array<plume::RenderFormat, 3> kNativePlumeTargetFormats{
    plume::RenderFormat::R8G8B8A8_UNORM,    // Rgba8
    plume::RenderFormat::R10G10B10A2_UNORM, // Rgb10a2
    plume::RenderFormat::R16G16_SNORM,      // Rg16Snorm
};

inline constexpr std::array<plume::RenderBlend, 13> kNativePlumeBlendFactors{
    plume::RenderBlend::ZERO,             // Zero
    plume::RenderBlend::ONE,              // One
    plume::RenderBlend::SRC_COLOR,        // SourceColor
    plume::RenderBlend::INV_SRC_COLOR,    // InverseSourceColor
    plume::RenderBlend::SRC_ALPHA,        // SourceAlpha
    plume::RenderBlend::INV_SRC_ALPHA,    // InverseSourceAlpha
    plume::RenderBlend::DEST_ALPHA,       // DestinationAlpha
    plume::RenderBlend::INV_DEST_ALPHA,   // InverseDestinationAlpha
    plume::RenderBlend::DEST_COLOR,       // DestinationColor
    plume::RenderBlend::INV_DEST_COLOR,   // InverseDestinationColor
    plume::RenderBlend::SRC_ALPHA_SAT,    // SourceAlphaSaturated
    plume::RenderBlend::BLEND_FACTOR,     // BlendFactor
    plume::RenderBlend::INV_BLEND_FACTOR, // InverseBlendFactor
};

inline constexpr std::array<plume::RenderBlendOperation, 5> kNativePlumeBlendOps{
    plume::RenderBlendOperation::ADD,          // Add
    plume::RenderBlendOperation::SUBTRACT,     // Subtract
    plume::RenderBlendOperation::REV_SUBTRACT, // ReverseSubtract
    plume::RenderBlendOperation::MIN,          // Minimum
    plume::RenderBlendOperation::MAX,          // Maximum
};

// An out-of-range value maps to the raw executor's fallback: unknown format,
// blend one, blend operation add.
constexpr plume::RenderFormat NativePlumeResourceFormat(NativeTextureFormat format)
{
    const auto index = static_cast<std::size_t>(format);
    return index < kNativePlumeResourceFormats.size() ? kNativePlumeResourceFormats[index] : plume::RenderFormat::UNKNOWN;
}

constexpr plume::RenderFormat NativePlumeTargetFormat(NativeDrawReplayTargetFormat format)
{
    const auto index = static_cast<std::size_t>(format);
    return index < kNativePlumeTargetFormats.size() ? kNativePlumeTargetFormats[index] : plume::RenderFormat::UNKNOWN;
}

constexpr plume::RenderFormat NativePlumeDepthFormat(NativeDepthFormat format)
{
    return format == NativeDepthFormat::D24S8 ? plume::RenderFormat::D24_UNORM_S8_UINT : plume::RenderFormat::UNKNOWN;
}

constexpr plume::RenderBlend NativePlumeBlendFactor(NativeDrawReplayBlendFactor factor)
{
    const auto index = static_cast<std::size_t>(factor);
    return index < kNativePlumeBlendFactors.size() ? kNativePlumeBlendFactors[index] : plume::RenderBlend::ONE;
}

constexpr plume::RenderBlendOperation NativePlumeBlendOp(NativeDrawReplayBlendOp op)
{
    const auto index = static_cast<std::size_t>(op);
    return index < kNativePlumeBlendOps.size() ? kNativePlumeBlendOps[index] : plume::RenderBlendOperation::ADD;
}

} // namespace rerevved::gpu
