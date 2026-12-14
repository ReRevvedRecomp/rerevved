#pragma once

#if !defined(_WIN32)
#error "native_backend_formats.h needs both D3D12 and Plume headers, which exist only on Windows"
#endif

#include "native_draw_replay.h"
#include "native_graphics_pipeline_desc.h"
#include "native_texture_desc.h"

#include <array>
#include <cstddef>

#include <d3d12.h>
#include <dxgiformat.h>
#include <plume_render_interface_types.h>

namespace rerevved::gpu
{

// Enum-to-API tables for the native draw replay. Each row carries the D3D12
// value used by the raw executor and the Plume value used by the Plume
// recorder. Rows are indexed by the replay enum value.

struct NativeFormatRow
{
    DXGI_FORMAT         d3d12;
    plume::RenderFormat plume;
};

struct NativeDepthFormatRow
{
    DXGI_FORMAT         d3d12;
    plume::RenderFormat plume;
};

struct NativeBlendFactorRow
{
    D3D12_BLEND        d3d12;
    plume::RenderBlend plume;
};

struct NativeBlendOpRow
{
    D3D12_BLEND_OP              d3d12;
    plume::RenderBlendOperation plume;
};

inline constexpr std::array<NativeFormatRow, 10> kNativeTextureFormats{ {
    { DXGI_FORMAT_R8G8B8A8_UNORM, plume::RenderFormat::R8G8B8A8_UNORM },
    { DXGI_FORMAT_R8_UNORM, plume::RenderFormat::R8_UNORM },
    { DXGI_FORMAT_BC1_UNORM, plume::RenderFormat::BC1_UNORM },
    { DXGI_FORMAT_BC2_UNORM, plume::RenderFormat::BC2_UNORM },
    { DXGI_FORMAT_BC3_UNORM, plume::RenderFormat::BC3_UNORM },
    { DXGI_FORMAT_R16G16B16A16_FLOAT, plume::RenderFormat::R16G16B16A16_FLOAT },
    { DXGI_FORMAT_R16G16_FLOAT, plume::RenderFormat::R16G16_FLOAT },
    { DXGI_FORMAT_R32_FLOAT, plume::RenderFormat::R32_FLOAT },
    { DXGI_FORMAT_R10G10B10A2_UNORM, plume::RenderFormat::R10G10B10A2_UNORM },
    { DXGI_FORMAT_R32_UINT, plume::RenderFormat::R32_UINT },
} };

inline constexpr std::array<NativeFormatRow, 3> kNativeTargetFormats{ {
    { DXGI_FORMAT_R8G8B8A8_UNORM, plume::RenderFormat::R8G8B8A8_UNORM },
    { DXGI_FORMAT_R10G10B10A2_UNORM, plume::RenderFormat::R10G10B10A2_UNORM },
    { DXGI_FORMAT_R16G16_SNORM, plume::RenderFormat::R16G16_SNORM },
} };

inline constexpr std::array<NativeDepthFormatRow, 1> kNativeDepthFormats{ {
    { DXGI_FORMAT_D24_UNORM_S8_UINT, plume::RenderFormat::D24_UNORM_S8_UINT },
} };

// Every format of a texture or attachment the executor creates, by
// NativeTextureFormat. The depth row is the typeless storage format.
inline constexpr std::array<NativeFormatRow, 13> kNativeResourceFormats{ {
    { DXGI_FORMAT_UNKNOWN, plume::RenderFormat::UNKNOWN },
    { DXGI_FORMAT_R8G8B8A8_UNORM, plume::RenderFormat::R8G8B8A8_UNORM },
    { DXGI_FORMAT_R8_UNORM, plume::RenderFormat::R8_UNORM },
    { DXGI_FORMAT_BC1_UNORM, plume::RenderFormat::BC1_UNORM },
    { DXGI_FORMAT_BC2_UNORM, plume::RenderFormat::BC2_UNORM },
    { DXGI_FORMAT_BC3_UNORM, plume::RenderFormat::BC3_UNORM },
    { DXGI_FORMAT_R16G16B16A16_FLOAT, plume::RenderFormat::R16G16B16A16_FLOAT },
    { DXGI_FORMAT_R16G16_FLOAT, plume::RenderFormat::R16G16_FLOAT },
    { DXGI_FORMAT_R32_FLOAT, plume::RenderFormat::R32_FLOAT },
    { DXGI_FORMAT_R10G10B10A2_UNORM, plume::RenderFormat::R10G10B10A2_UNORM },
    { DXGI_FORMAT_R32_UINT, plume::RenderFormat::R32_UINT },
    { DXGI_FORMAT_R16G16_SNORM, plume::RenderFormat::R16G16_SNORM },
    { DXGI_FORMAT_R24G8_TYPELESS, plume::RenderFormat::D24_UNORM_S8_UINT },
} };

inline constexpr std::array<NativeBlendFactorRow, 13> kNativeBlendFactors{ {
    { D3D12_BLEND_ZERO, plume::RenderBlend::ZERO },
    { D3D12_BLEND_ONE, plume::RenderBlend::ONE },
    { D3D12_BLEND_SRC_COLOR, plume::RenderBlend::SRC_COLOR },
    { D3D12_BLEND_INV_SRC_COLOR, plume::RenderBlend::INV_SRC_COLOR },
    { D3D12_BLEND_SRC_ALPHA, plume::RenderBlend::SRC_ALPHA },
    { D3D12_BLEND_INV_SRC_ALPHA, plume::RenderBlend::INV_SRC_ALPHA },
    { D3D12_BLEND_DEST_ALPHA, plume::RenderBlend::DEST_ALPHA },
    { D3D12_BLEND_INV_DEST_ALPHA, plume::RenderBlend::INV_DEST_ALPHA },
    { D3D12_BLEND_DEST_COLOR, plume::RenderBlend::DEST_COLOR },
    { D3D12_BLEND_INV_DEST_COLOR, plume::RenderBlend::INV_DEST_COLOR },
    { D3D12_BLEND_SRC_ALPHA_SAT, plume::RenderBlend::SRC_ALPHA_SAT },
    { D3D12_BLEND_BLEND_FACTOR, plume::RenderBlend::BLEND_FACTOR },
    { D3D12_BLEND_INV_BLEND_FACTOR, plume::RenderBlend::INV_BLEND_FACTOR },
} };

inline constexpr std::array<NativeBlendOpRow, 5> kNativeBlendOps{ {
    { D3D12_BLEND_OP_ADD, plume::RenderBlendOperation::ADD },
    { D3D12_BLEND_OP_SUBTRACT, plume::RenderBlendOperation::SUBTRACT },
    { D3D12_BLEND_OP_REV_SUBTRACT, plume::RenderBlendOperation::REV_SUBTRACT },
    { D3D12_BLEND_OP_MIN, plume::RenderBlendOperation::MIN },
    { D3D12_BLEND_OP_MAX, plume::RenderBlendOperation::MAX },
} };

// An out-of-range value maps to the raw executor's historical fallback.
template <class Row, std::size_t Count, class Enum>
constexpr const Row* NativeBackendRow(const std::array<Row, Count>& table, Enum value)
{
    const auto index = static_cast<std::size_t>(value);
    return index < Count ? &table[index] : nullptr;
}

constexpr DXGI_FORMAT NativeTextureFormatD3D12(NativeDrawReplayTextureFormat format)
{
    const auto* row = NativeBackendRow(kNativeTextureFormats, format);
    return row ? row->d3d12 : DXGI_FORMAT_UNKNOWN;
}

constexpr plume::RenderFormat NativeTextureFormatPlume(NativeDrawReplayTextureFormat format)
{
    const auto* row = NativeBackendRow(kNativeTextureFormats, format);
    return row ? row->plume : plume::RenderFormat::UNKNOWN;
}

constexpr DXGI_FORMAT NativeTargetFormatD3D12(NativeDrawReplayTargetFormat format)
{
    const auto* row = NativeBackendRow(kNativeTargetFormats, format);
    return row ? row->d3d12 : DXGI_FORMAT_UNKNOWN;
}

constexpr plume::RenderFormat NativeTargetFormatPlume(NativeDrawReplayTargetFormat format)
{
    const auto* row = NativeBackendRow(kNativeTargetFormats, format);
    return row ? row->plume : plume::RenderFormat::UNKNOWN;
}

constexpr DXGI_FORMAT NativeDepthFormatD3D12(NativeDepthFormat format)
{
    const auto* row = NativeBackendRow(kNativeDepthFormats, format);
    return row ? row->d3d12 : DXGI_FORMAT_UNKNOWN;
}

constexpr plume::RenderFormat NativeDepthFormatPlume(NativeDepthFormat format)
{
    const auto* row = NativeBackendRow(kNativeDepthFormats, format);
    return row ? row->plume : plume::RenderFormat::UNKNOWN;
}

constexpr DXGI_FORMAT NativeResourceFormatD3D12(NativeTextureFormat format)
{
    const auto* row = NativeBackendRow(kNativeResourceFormats, format);
    return row ? row->d3d12 : DXGI_FORMAT_UNKNOWN;
}

constexpr plume::RenderFormat NativeResourceFormatPlume(NativeTextureFormat format)
{
    const auto* row = NativeBackendRow(kNativeResourceFormats, format);
    return row ? row->plume : plume::RenderFormat::UNKNOWN;
}

constexpr NativeTextureFormat NativeResourceFormatFromD3D12(DXGI_FORMAT format)
{
    for (std::size_t index = 1; index < kNativeResourceFormats.size(); ++index)
        if (kNativeResourceFormats[index].d3d12 == format)
            return static_cast<NativeTextureFormat>(index);
    return NativeTextureFormat::Unknown;
}

constexpr D3D12_BLEND NativeBlendFactorD3D12(NativeDrawReplayBlendFactor factor)
{
    const auto* row = NativeBackendRow(kNativeBlendFactors, factor);
    return row ? row->d3d12 : D3D12_BLEND_ONE;
}

constexpr plume::RenderBlend NativeBlendFactorPlume(NativeDrawReplayBlendFactor factor)
{
    const auto* row = NativeBackendRow(kNativeBlendFactors, factor);
    return row ? row->plume : plume::RenderBlend::ONE;
}

constexpr D3D12_BLEND_OP NativeBlendOpD3D12(NativeDrawReplayBlendOp op)
{
    const auto* row = NativeBackendRow(kNativeBlendOps, op);
    return row ? row->d3d12 : D3D12_BLEND_OP_ADD;
}

constexpr plume::RenderBlendOperation NativeBlendOpPlume(NativeDrawReplayBlendOp op)
{
    const auto* row = NativeBackendRow(kNativeBlendOps, op);
    return row ? row->plume : plume::RenderBlendOperation::ADD;
}

} // namespace rerevved::gpu
