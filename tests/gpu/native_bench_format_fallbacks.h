#pragma once

#include "gpu/d3d12/native_backend_formats.h"

namespace rerevved::tests
{

using namespace rerevved::gpu;

// The bench keeps its own out-of-range behavior on top of the shared table:
// formats fall back to RGBA8 and blend values follow the enum order plus one.
inline bool benchInRange(std::size_t index, std::size_t count)
{
    return index < count;
}

inline std::pair<plume::RenderFormat, DXGI_FORMAT> benchTextureFormat(NativeDrawReplayTextureFormat format)
{
    if (!benchInRange(static_cast<std::size_t>(format), kNativeTextureFormats.size()))
        format = NativeDrawReplayTextureFormat::Rgba8;
    return { NativeTextureFormatPlume(format), NativeTextureFormatD3D12(format) };
}

inline std::pair<plume::RenderFormat, DXGI_FORMAT> benchTargetFormat(NativeDrawReplayTargetFormat format)
{
    if (!benchInRange(static_cast<std::size_t>(format), kNativeTargetFormats.size()))
        format = NativeDrawReplayTargetFormat::Rgba8;
    return { NativeTargetFormatPlume(format), NativeTargetFormatD3D12(format) };
}

inline plume::RenderBlend benchBlendPlume(NativeDrawReplayBlendFactor factor)
{
    return benchInRange(static_cast<std::size_t>(factor), kNativeBlendFactors.size()) ? NativeBlendFactorPlume(factor) : static_cast<plume::RenderBlend>(int(factor) + 1);
}

inline plume::RenderBlendOperation benchBlendOpPlume(NativeDrawReplayBlendOp op)
{
    return benchInRange(static_cast<std::size_t>(op), kNativeBlendOps.size()) ? NativeBlendOpPlume(op) : static_cast<plume::RenderBlendOperation>(int(op) + 1);
}

inline D3D12_BLEND benchBlendD3D12(NativeDrawReplayBlendFactor factor)
{
    return benchInRange(static_cast<std::size_t>(factor), kNativeBlendFactors.size()) ? NativeBlendFactorD3D12(factor) : static_cast<D3D12_BLEND>(int(factor) + 1);
}

inline D3D12_BLEND_OP benchBlendOpD3D12(NativeDrawReplayBlendOp op)
{
    return benchInRange(static_cast<std::size_t>(op), kNativeBlendOps.size()) ? NativeBlendOpD3D12(op) : static_cast<D3D12_BLEND_OP>(int(op) + 1);
}

} // namespace rerevved::tests
