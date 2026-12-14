#pragma once

#include <cstdint>

#if defined(_WIN32)

#include "native_renderer_d3d12.h"

#include <d3d12.h>
#include <wrl/client.h>

namespace rerevved::gpu
{

// An upload-heap buffer mapped for its whole life. Releasing the resource
// ends the mapping; upload heaps allow persistent maps.
struct NativeUploadBuffer
{
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::uint8_t*                          mapped = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS              gpu    = 0;

    explicit operator bool() const noexcept
    {
        return resource && mapped;
    }
};

NativeUploadBuffer CreateNativeUploadBuffer(ID3D12Device* device, std::uint64_t bytes, const detail::NativeCommandListHook* tap = nullptr);

} // namespace rerevved::gpu

#endif
