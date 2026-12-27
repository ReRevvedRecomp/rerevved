#include "native_upload_buffer_d3d12.h"

#if defined(_WIN32)

#include "native_d3d12_buffer.h"

namespace rerevved::gpu
{

NativeUploadBuffer CreateNativeUploadBuffer(ID3D12Device* device, std::uint64_t bytes, const detail::NativeCommandListHook* tap)
{
    NativeUploadBuffer buffer;
    if (!device || bytes == 0)
        return buffer;
    if (FAILED(CreateD3D12Buffer(device, { bytes, kNativeUploadBufferUsage, NativeBufferMemory::Upload }, buffer.resource, tap)))
        return {};
    void*             mapped = nullptr;
    const D3D12_RANGE noRead{ 0, 0 };
    if (FAILED(buffer.resource->Map(0, &noRead, &mapped)) || !mapped)
        return {};
    buffer.mapped = static_cast<std::uint8_t*>(mapped);
    buffer.gpu    = buffer.resource->GetGPUVirtualAddress();
    return buffer;
}

} // namespace rerevved::gpu

#endif
