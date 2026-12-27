#pragma once

#if defined(_WIN32)

#include "native_buffer_desc.h"
#include "native_renderer_d3d12.h"

#include <cstdint>

#include <d3d12.h>
#include <wrl/client.h>

namespace rerevved::gpu
{

struct D3D12BufferRequest
{
    D3D12_HEAP_PROPERTIES heap{};
    D3D12_RESOURCE_DESC   desc{};
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

// Upload buffers rest in GENERIC_READ, readback buffers in COPY_DEST and
// device-local buffers in COMMON, from which they promote at their first copy
// or read.
D3D12BufferRequest MakeD3D12BufferRequest(const NativeBufferDesc& desc);

HRESULT CreateD3D12Buffer(ID3D12Device*                           device,
                          const NativeBufferDesc&                 desc,
                          Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
                          const detail::NativeCommandListHook*    tap);

void ReportD3D12BufferCreated(const detail::NativeCommandListHook* tap, const D3D12BufferRequest& request);

// A readback buffer mapped for CPU reads of a range, unmapped with no bytes
// written when this goes out of scope. Offsets of data() are buffer offsets.
class D3D12ReadbackMap
{
public:
    D3D12ReadbackMap(ID3D12Resource* buffer, NativeBufferRange range) noexcept;
    ~D3D12ReadbackMap();
    D3D12ReadbackMap(const D3D12ReadbackMap&)            = delete;
    D3D12ReadbackMap& operator=(const D3D12ReadbackMap&) = delete;

    explicit operator bool() const noexcept
    {
        return data_ != nullptr;
    }

    const std::uint8_t* data() const noexcept
    {
        return data_;
    }

private:
    ID3D12Resource*     buffer_ = nullptr;
    const std::uint8_t* data_   = nullptr;
};

} // namespace rerevved::gpu

#endif
