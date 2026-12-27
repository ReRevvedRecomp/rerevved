#if defined(_WIN32)

#include "native_d3d12_texture.h"

#include "native_backend_formats.h"

#include <array>
#include <cstddef>
#include <limits>

namespace rerevved::gpu
{

namespace
{

constexpr D3D12_RESOURCE_FLAGS kTargetFlags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

constexpr std::array<DXGI_FORMAT, 4> kGuestWordCastFormats{ DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16_FLOAT };

// A legacy creation has no initial layout; the sentinel keeps it apart from
// layout zero.
constexpr std::uint32_t kLegacyLayout = 0xFFFFFFFFU;

bool isDepthFormat(DXGI_FORMAT format) noexcept
{
    return format == DXGI_FORMAT_D16_UNORM || format == DXGI_FORMAT_D24_UNORM_S8_UINT || format == DXGI_FORMAT_D32_FLOAT || format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

void fillHeap(detail::NativeTextureCreation& out, const D3D12_HEAP_PROPERTIES& heap)
{
    out.heapType                 = heap.Type;
    out.heapCpuPageProperty      = heap.CPUPageProperty;
    out.heapMemoryPoolPreference = heap.MemoryPoolPreference;
    out.heapCreationNodeMask     = heap.CreationNodeMask;
    out.heapVisibleNodeMask      = heap.VisibleNodeMask;
    out.heapFlags                = D3D12_HEAP_FLAG_NONE;
}

void reportTextureCreated(const detail::NativeCommandListHook* tap,
                          const D3D12_HEAP_PROPERTIES&         heap,
                          const D3D12_RESOURCE_DESC&           desc,
                          D3D12_RESOURCE_STATES                state,
                          const D3D12_CLEAR_VALUE*             clear)
{
    if (!tap || !tap->textureCreated)
        return;
    detail::NativeTextureCreation out;
    fillHeap(out, heap);
    out.dimension        = desc.Dimension;
    out.alignment        = desc.Alignment;
    out.width            = desc.Width;
    out.height           = desc.Height;
    out.depthOrArraySize = desc.DepthOrArraySize;
    out.mipLevels        = desc.MipLevels;
    out.format           = desc.Format;
    out.sampleCount      = desc.SampleDesc.Count;
    out.sampleQuality    = desc.SampleDesc.Quality;
    out.layout           = desc.Layout;
    out.flags            = desc.Flags;
    out.initialState     = state;
    out.initialLayout    = kLegacyLayout;
    out.enhanced         = false;
    if (clear)
    {
        out.hasClearValue = true;
        out.clearFormat   = clear->Format;
        if (isDepthFormat(clear->Format))
        {
            out.clearDepth   = clear->DepthStencil.Depth;
            out.clearStencil = clear->DepthStencil.Stencil;
        }
        else
        {
            for (std::size_t component = 0; component < 4; ++component)
                out.clearColor[component] = clear->Color[component];
        }
    }
    tap->textureCreated(tap->user, out);
}

void reportTextureCreated(const detail::NativeCommandListHook* tap,
                          const D3D12_HEAP_PROPERTIES&         heap,
                          const D3D12_RESOURCE_DESC1&          desc,
                          D3D12_BARRIER_LAYOUT                 layout,
                          UINT                                 castableCount,
                          const DXGI_FORMAT*                   castable)
{
    if (!tap || !tap->textureCreated)
        return;
    detail::NativeTextureCreation out;
    fillHeap(out, heap);
    out.dimension        = desc.Dimension;
    out.alignment        = desc.Alignment;
    out.width            = desc.Width;
    out.height           = desc.Height;
    out.depthOrArraySize = desc.DepthOrArraySize;
    out.mipLevels        = desc.MipLevels;
    out.format           = desc.Format;
    out.sampleCount      = desc.SampleDesc.Count;
    out.sampleQuality    = desc.SampleDesc.Quality;
    out.layout           = desc.Layout;
    out.flags            = desc.Flags;
    out.initialState     = 0;
    out.initialLayout    = static_cast<std::uint32_t>(layout);
    out.enhanced         = true;
    out.castableCount    = castableCount;
    for (UINT index = 0; index < castableCount && index < std::size(out.castable); ++index)
        out.castable[index] = castable[index];
    tap->textureCreated(tap->user, out);
}

D3D12_RESOURCE_DESC1 castableDesc(const D3D12TextureRequest& request)
{
    D3D12_RESOURCE_DESC1 desc1{};
    desc1.Dimension        = request.desc.Dimension;
    desc1.Alignment        = request.desc.Alignment;
    desc1.Width            = request.desc.Width;
    desc1.Height           = request.desc.Height;
    desc1.DepthOrArraySize = request.desc.DepthOrArraySize;
    desc1.MipLevels        = request.desc.MipLevels;
    desc1.Format           = request.desc.Format;
    desc1.SampleDesc       = request.desc.SampleDesc;
    desc1.Layout           = request.desc.Layout;
    desc1.Flags            = request.desc.Flags;
    return desc1;
}

} // namespace

D3D12TextureRequest MakeD3D12TextureRequest(const NativeTextureDesc& desc)
{
    D3D12TextureRequest request;
    request.heap.Type             = D3D12_HEAP_TYPE_DEFAULT;
    request.desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    request.desc.Alignment        = desc.alignment;
    request.desc.Width            = desc.width;
    request.desc.Height           = desc.height;
    request.desc.DepthOrArraySize = desc.arraySize;
    request.desc.MipLevels        = desc.mipLevels;
    request.desc.Format           = NativeResourceFormatD3D12(desc.format);
    request.desc.SampleDesc       = { desc.sampleCount, 0 };
    request.desc.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    request.desc.Flags            = D3D12TextureFlags(desc.usage);
    request.castable              = desc.castable;
    switch (desc.initialUse)
    {
        case NativeTextureInitialUse::CopyDestination:
            request.state = D3D12_RESOURCE_STATE_COPY_DEST;
            break;
        case NativeTextureInitialUse::ColorTarget:
            request.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            break;
        case NativeTextureInitialUse::DepthTarget:
            request.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            break;
    }
    if (desc.hasClearColor)
    {
        request.hasClearValue     = true;
        request.clearValue.Format = request.desc.Format;
        for (std::size_t component = 0; component < 4; ++component)
            request.clearValue.Color[component] = desc.clearColor[component];
    }
    return request;
}

std::optional<NativeTextureDesc> NativeTextureDescOf(const D3D12_RESOURCE_DESC& desc)
{
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN || desc.SampleDesc.Quality != 0 ||
        (desc.Flags & ~kTargetFlags) != 0 || desc.Width > std::numeric_limits<std::uint32_t>::max())
        return std::nullopt;
    const auto format = NativeResourceFormatFromD3D12(desc.Format);
    if (format == NativeTextureFormat::Unknown && desc.Format != DXGI_FORMAT_UNKNOWN)
        return std::nullopt;
    NativeTextureDesc described;
    described.width       = static_cast<std::uint32_t>(desc.Width);
    described.height      = desc.Height;
    described.arraySize   = desc.DepthOrArraySize;
    described.mipLevels   = desc.MipLevels;
    described.sampleCount = desc.SampleDesc.Count;
    described.format      = format;
    described.alignment   = desc.Alignment;
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        described.usage |= kNativeTextureColorTarget;
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
        described.usage |= kNativeTextureDepthTarget;
    return described;
}

std::uint64_t D3D12TextureAllocationBytes(ID3D12Device* device, const D3D12TextureRequest& request)
{
    return device->GetResourceAllocationInfo(0, 1, &request.desc).SizeInBytes;
}

std::uint64_t D3D12ResourceAllocationBytes(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc)
{
    return device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
}

HRESULT CreateD3D12Texture(ID3D12Device*                           device,
                           ID3D12Device10*                         castingDevice,
                           const D3D12TextureRequest&              request,
                           Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
                           const detail::NativeCommandListHook*    tap)
{
    HRESULT created = E_NOINTERFACE;
    if (!request.castable)
    {
        created = device->CreateCommittedResource(&request.heap,
                                                  D3D12_HEAP_FLAG_NONE,
                                                  &request.desc,
                                                  request.state,
                                                  request.hasClearValue ? &request.clearValue : nullptr,
                                                  IID_PPV_ARGS(&resource));
    }
    else if (castingDevice)
    {
        const auto desc1 = castableDesc(request);
        created          = castingDevice->CreateCommittedResource3(&request.heap, D3D12_HEAP_FLAG_NONE, &desc1, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, static_cast<UINT32>(kGuestWordCastFormats.size()), kGuestWordCastFormats.data(), IID_PPV_ARGS(&resource));
    }
    if (SUCCEEDED(created))
        ReportD3D12TextureCreated(tap, request);
    return created;
}

void ReportD3D12TextureCreated(const detail::NativeCommandListHook* tap, const D3D12TextureRequest& request)
{
    if (!tap || !tap->textureCreated)
        return;
    if (!request.castable)
    {
        reportTextureCreated(tap, request.heap, request.desc, request.state, request.hasClearValue ? &request.clearValue : nullptr);
        return;
    }
    const auto desc1 = castableDesc(request);
    reportTextureCreated(tap, request.heap, desc1, D3D12_BARRIER_LAYOUT_COMMON, static_cast<UINT>(kGuestWordCastFormats.size()), kGuestWordCastFormats.data());
}

} // namespace rerevved::gpu

#endif
