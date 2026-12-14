#pragma once

#if defined(_WIN32)

#include "native_backend_formats.h"
#include "native_renderer_d3d12.h"
#include "native_texture_desc.h"

#include <cstdint>
#include <optional>

#include <d3d12.h>
#include <wrl/client.h>

namespace rerevved::gpu
{

// The allocation a default-heap texture or attachment was created with.
// GetDesc reports the placement alignment, which requests leave 0, and not
// the castable formats a guest-word texture was created with.
struct PooledTextureKey
{
    std::uint32_t dimension = 0, height = 0, format = 0, samples = 0, quality = 0, layout = 0, flags = 0;
    std::uint64_t width            = 0;
    std::uint16_t depthOrArraySize = 0, mipLevels = 0;
    bool          castable = false;

    auto operator<=>(const PooledTextureKey&) const = default;
};

inline D3D12_RESOURCE_FLAGS D3D12TextureFlags(std::uint8_t usage) noexcept
{
    return ((usage & kNativeTextureColorTarget) ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE) |
           ((usage & kNativeTextureDepthTarget) ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE);
}

inline PooledTextureKey pooledTextureKey(const NativeTextureDesc& desc) noexcept
{
    return { static_cast<std::uint32_t>(D3D12_RESOURCE_DIMENSION_TEXTURE2D), desc.height, static_cast<std::uint32_t>(NativeResourceFormatD3D12(desc.format)), desc.sampleCount, 0, static_cast<std::uint32_t>(D3D12_TEXTURE_LAYOUT_UNKNOWN), static_cast<std::uint32_t>(D3D12TextureFlags(desc.usage)), desc.width, desc.arraySize, desc.mipLevels, desc.castable };
}

inline PooledTextureKey pooledTextureKey(const D3D12_RESOURCE_DESC& desc, bool castable = false) noexcept
{
    return { static_cast<std::uint32_t>(desc.Dimension), desc.Height, static_cast<std::uint32_t>(desc.Format), desc.SampleDesc.Count, desc.SampleDesc.Quality, static_cast<std::uint32_t>(desc.Layout), static_cast<std::uint32_t>(desc.Flags), desc.Width, desc.DepthOrArraySize, desc.MipLevels, castable };
}

struct D3D12TextureRequest
{
    D3D12_HEAP_PROPERTIES heap{};
    D3D12_RESOURCE_DESC   desc{};
    D3D12_RESOURCE_STATES state         = D3D12_RESOURCE_STATE_COMMON;
    bool                  hasClearValue = false;
    D3D12_CLEAR_VALUE     clearValue{};
    // Created through a castable-format device in the COMMON layout.
    bool castable = false;
};

D3D12TextureRequest MakeD3D12TextureRequest(const NativeTextureDesc& desc);

std::optional<NativeTextureDesc> NativeTextureDescOf(const D3D12_RESOURCE_DESC& desc);

std::uint64_t D3D12TextureAllocationBytes(ID3D12Device* device, const D3D12TextureRequest& request);
std::uint64_t D3D12ResourceAllocationBytes(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc);

HRESULT CreateD3D12Texture(ID3D12Device*                           device,
                           ID3D12Device10*                         castingDevice,
                           const D3D12TextureRequest&              request,
                           Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
                           const detail::NativeCommandListHook*    tap);

void ReportD3D12TextureCreated(const detail::NativeCommandListHook* tap, const D3D12TextureRequest& request);

} // namespace rerevved::gpu

#endif
