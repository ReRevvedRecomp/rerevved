#if defined(_WIN32)

#include "native_d3d12_buffer.h"

namespace rerevved::gpu
{

D3D12BufferRequest MakeD3D12BufferRequest(const NativeBufferDesc& desc)
{
    D3D12BufferRequest request;
    request.desc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    request.desc.Width            = desc.size;
    request.desc.Height           = 1;
    request.desc.DepthOrArraySize = 1;
    request.desc.MipLevels        = 1;
    request.desc.SampleDesc.Count = 1;
    request.desc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    switch (desc.memory)
    {
        case NativeBufferMemory::DeviceLocal:
            request.heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            request.state     = D3D12_RESOURCE_STATE_COMMON;
            break;
        case NativeBufferMemory::Upload:
            request.heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            request.state     = D3D12_RESOURCE_STATE_GENERIC_READ;
            break;
        case NativeBufferMemory::Readback:
            request.heap.Type = D3D12_HEAP_TYPE_READBACK;
            request.state     = D3D12_RESOURCE_STATE_COPY_DEST;
            break;
    }
    return request;
}

HRESULT CreateD3D12Buffer(ID3D12Device*                           device,
                          const NativeBufferDesc&                 desc,
                          Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
                          const detail::NativeCommandListHook*    tap)
{
    const auto    request = MakeD3D12BufferRequest(desc);
    const HRESULT created = device->CreateCommittedResource(&request.heap, D3D12_HEAP_FLAG_NONE, &request.desc, request.state, nullptr, IID_PPV_ARGS(&resource));
    if (SUCCEEDED(created))
        ReportD3D12BufferCreated(tap, request);
    return created;
}

void ReportD3D12BufferCreated(const detail::NativeCommandListHook* tap, const D3D12BufferRequest& request)
{
    if (!tap || !tap->bufferCreated)
        return;
    detail::NativeBufferCreation out;
    out.heapType                 = request.heap.Type;
    out.heapCpuPageProperty      = request.heap.CPUPageProperty;
    out.heapMemoryPoolPreference = request.heap.MemoryPoolPreference;
    out.heapCreationNodeMask     = request.heap.CreationNodeMask;
    out.heapVisibleNodeMask      = request.heap.VisibleNodeMask;
    out.heapFlags                = D3D12_HEAP_FLAG_NONE;
    out.dimension                = request.desc.Dimension;
    out.alignment                = request.desc.Alignment;
    out.width                    = request.desc.Width;
    out.height                   = request.desc.Height;
    out.depthOrArraySize         = request.desc.DepthOrArraySize;
    out.mipLevels                = request.desc.MipLevels;
    out.format                   = request.desc.Format;
    out.sampleCount              = request.desc.SampleDesc.Count;
    out.sampleQuality            = request.desc.SampleDesc.Quality;
    out.layout                   = request.desc.Layout;
    out.flags                    = request.desc.Flags;
    out.initialState             = request.state;
    tap->bufferCreated(tap->user, out);
}

D3D12ReadbackMap::D3D12ReadbackMap(ID3D12Resource* buffer, NativeBufferRange range) noexcept
{
    void*             mapped = nullptr;
    const D3D12_RANGE read{ static_cast<SIZE_T>(range.begin), static_cast<SIZE_T>(range.end) };
    if (SUCCEEDED(buffer->Map(0, &read, &mapped)))
    {
        buffer_ = buffer;
        data_   = static_cast<const std::uint8_t*>(mapped);
    }
}

D3D12ReadbackMap::~D3D12ReadbackMap()
{
    if (buffer_)
    {
        const D3D12_RANGE written{ 0, 0 };
        buffer_->Unmap(0, &written);
    }
}

} // namespace rerevved::gpu

#endif
