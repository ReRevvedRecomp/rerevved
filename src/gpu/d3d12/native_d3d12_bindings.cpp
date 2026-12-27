#if defined(_WIN32)

#include "native_d3d12_bindings.h"

#include <cstring>
#include <functional>
#include <optional>
#include <string_view>

namespace rerevved::gpu
{

namespace
{

void bump(std::atomic<std::uint64_t>* counter, std::uint64_t amount = 1)
{
    if (counter)
        counter->fetch_add(amount, std::memory_order_relaxed);
}

void bump(std::uint64_t* counter)
{
    if (counter)
        ++*counter;
}

std::uint32_t descriptorIndex(D3D12_CPU_DESCRIPTOR_HANDLE handle, D3D12_CPU_DESCRIPTOR_HANDLE base, std::uint32_t stride)
{
    return static_cast<std::uint32_t>((handle.ptr - base.ptr) / stride);
}

} // namespace

D3D12Bindings::D3D12Bindings(ID3D12Device* device, std::uint32_t viewStride, std::uint32_t samplerStride, bool skipNullCubeSrv, const D3D12BindingCounters& counters, const detail::NativeCommandListHook* tap)
: device_(device)
, viewStride_(viewStride)
, samplerStride_(samplerStride)
, skipNullCubeSrv_(skipNullCubeSrv)
, counters_(counters)
, tap_(tap)
{
}

void D3D12Bindings::Observe(detail::NativeDescriptorWrite::Kind kind, std::uint32_t index, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* view, const D3D12_SAMPLER_DESC* sampler) const
{
    if (tap_ && tap_->descriptorWritten)
        tap_->descriptorWritten(tap_->user, { kind, index, resource, view, sampler });
}

void D3D12Bindings::ObserveHelperView(const D3D12DrawTables& draw, D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* view) const
{
    if (tap_)
        Observe(detail::NativeDescriptorWrite::Kind::HelperView, descriptorIndex(handle, draw.viewCpu, viewStride_), resource, view, nullptr);
}

bool D3D12Bindings::EnsureDrawHeaps(D3D12DrawTables& draw) const
{
    if (draw.viewCpu.ptr && !draw.srvHeap)
        return true;
    if (!draw.srvHeap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        desc.NumDescriptors = kDrawViewRegion;
        desc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HRESULT result      = device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&draw.srvHeap));
        if (FAILED(result))
        {
            return false;
        }
        draw.forgetDescriptors();
        draw.viewCpu = draw.srvHeap->GetCPUDescriptorHandleForHeapStart();
        draw.viewGpu = draw.srvHeap->GetGPUDescriptorHandleForHeapStart();
        if (counters_.heapCreations)
            ++*counters_.heapCreations;
    }
    if (!draw.samplerHeap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        desc.NumDescriptors = kNativeDrawReplayTextureSlots;
        desc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HRESULT result      = device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&draw.samplerHeap));
        if (FAILED(result))
        {
            return false;
        }
        draw.samplerDescriptorMask = 0;
        if (counters_.heapCreations)
            ++*counters_.heapCreations;
    }
    return true;
}

void D3D12Bindings::BindFrameRegion(D3D12DrawTables& draw, ID3D12DescriptorHeap* ownerViewHeap, std::size_t slot) const
{
    const auto offset = slot * kDrawViewRegion * viewStride_;
    auto       cpu    = ownerViewHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += offset;
    if (draw.viewCpu.ptr != cpu.ptr)
    {
        draw.forgetDescriptors();
        draw.viewCpu = cpu;
        draw.viewGpu = ownerViewHeap->GetGPUDescriptorHandleForHeapStart();
        draw.viewGpu.ptr += offset;
    }
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12Bindings::BindTextureTable(D3D12DrawTables& draw, FrameTextureTable* recorded, const D3D12TextureView* views, std::uint32_t count, bool memoHit) const
{
    D3D12_GPU_DESCRIPTOR_HANDLE table = draw.viewGpu;
    table.ptr += static_cast<UINT64>(3) * viewStride_;
    bool tableBorrowed = memoHit;
    if (memoHit)
    {
        table = recorded->gpu;
        bump(counters_.srvTableReuses);
        bump(counters_.textureSetMemoHits);
    }
    else if (recorded)
    {
        const auto& previous = *recorded;
        tableBorrowed        = previous.count == count;
        for (UINT slot = 0; tableBorrowed && slot < count; ++slot)
            tableBorrowed = views[slot].serial && views[slot].serial == previous.serials[slot] &&
                            std::memcmp(&views[slot].srv, &previous.views[slot], sizeof(previous.views[slot])) == 0;
        if (tableBorrowed)
        {
            table = previous.gpu;
            bump(counters_.srvTableReuses);
        }
    }
    for (UINT slot = 0; !tableBorrowed && slot < count; ++slot)
    {
        const auto& view    = views[slot];
        const auto& srv     = view.srv;
        auto&       written = draw.textureDescriptors[slot];
        if (view.serial && written.serial == view.serial && std::memcmp(&written.srv, &srv, sizeof(srv)) == 0)
        {
            bump(counters_.descriptorReuses);
            bump(counters_.textureViewReuses);
            continue;
        }
        bump(counters_.textureSrvWrites);
        written.serial     = view.serial;
        written.srv        = srv;
        auto textureHandle = draw.viewCpu;
        textureHandle.ptr += static_cast<SIZE_T>(3 + slot) * viewStride_;
        Observe(detail::NativeDescriptorWrite::Kind::TextureView, descriptorIndex(textureHandle, draw.viewCpu, viewStride_), view.resource.Get(), &srv, nullptr);
        device_->CreateShaderResourceView(view.resource.Get(), &srv, textureHandle);
        draw.nullCubeViews[3 + slot] = {};

        auto cubeHandle = draw.viewCpu;
        cubeHandle.ptr += static_cast<SIZE_T>(3 + count + slot) * viewStride_;
        D3D12_SHADER_RESOURCE_VIEW_DESC cubeSrv = srv;
        cubeSrv.ViewDimension                   = D3D12_SRV_DIMENSION_TEXTURECUBE;
        cubeSrv.TextureCube.MostDetailedMip     = 0;
        cubeSrv.TextureCube.MipLevels           = view.mipLevels;
        cubeSrv.TextureCube.ResourceMinLODClamp = 0.0F;
        if (view.cube)
        {
            Observe(detail::NativeDescriptorWrite::Kind::CubeView, descriptorIndex(cubeHandle, draw.viewCpu, viewStride_), view.resource.Get(), &cubeSrv, nullptr);
            device_->CreateShaderResourceView(view.resource.Get(), &cubeSrv, cubeHandle);
            draw.nullCubeViews[3 + count + slot] = {};
            bump(counters_.textureSrvWrites);
        }
        else
        {
            // A null cube SRV keeps the space-2 range valid for 2D recipes; the position keeps it until another
            // write there or a reset of the draw's descriptors.
            const D3D12DrawTables::NullCubeView null{ srv.Format, srv.Shader4ComponentMapping, view.mipLevels, true };
            auto&                               held = draw.nullCubeViews[3 + count + slot];
            if (!skipNullCubeSrv_ || held != null)
            {
                Observe(detail::NativeDescriptorWrite::Kind::NullCubeView, descriptorIndex(cubeHandle, draw.viewCpu, viewStride_), nullptr, &cubeSrv, nullptr);
                device_->CreateShaderResourceView(nullptr, &cubeSrv, cubeHandle);
                held = null;
                bump(counters_.textureSrvWrites);
            }
        }
    }
    if (recorded && !tableBorrowed)
    {
        // This region now holds the draw's whole table; a binding without a
        // serial makes it unusable as a key.
        auto& previous = *recorded;
        previous.count = count;
        previous.gpu   = table;
        for (UINT slot = 0; slot < count; ++slot)
        {
            previous.serials[slot] = views[slot].serial;
            previous.views[slot]   = views[slot].srv;
            if (!views[slot].serial)
                previous.count = 0;
        }
    }
    return table;
}

bool D3D12Bindings::BindFrameSamplerTable(FrameSamplerTables& tables, ID3D12DescriptorHeap* heap, std::size_t capacity, const D3D12_SAMPLER_DESC* table, std::uint32_t count, D3D12_GPU_DESCRIPTOR_HANDLE& handle) const
{
    const auto bytes = count * sizeof(D3D12_SAMPLER_DESC);
    const auto equal = [&](std::uint32_t offset)
    {
        return offset + count <= tables.entries.size() && std::memcmp(tables.entries.data() + offset, table, bytes) == 0;
    };
    std::optional<std::uint32_t> found;
    if (tables.lastCount == count && equal(tables.lastOffset))
        found = tables.lastOffset;
    const auto hash = found ? 0 : std::hash<std::string_view>{}({ reinterpret_cast<const char*>(table), bytes });
    if (!found)
    {
        const auto [first, last] = tables.tables.equal_range(hash);
        for (auto entry = first; entry != last && !found; ++entry)
            if (equal(entry->second))
                found = entry->second;
    }
    if (found)
    {
        bump(counters_.samplerTableHits);
        bump(counters_.descriptorReuses, count);
    }
    else
    {
        if (tables.entries.size() + count > capacity)
            return false;
        found              = static_cast<std::uint32_t>(tables.entries.size());
        const auto start   = heap->GetCPUDescriptorHandleForHeapStart();
        auto       written = start;
        written.ptr += static_cast<SIZE_T>(*found) * samplerStride_;
        for (std::uint32_t slot = 0; slot < count; ++slot, written.ptr += samplerStride_)
        {
            Observe(detail::NativeDescriptorWrite::Kind::Sampler, descriptorIndex(written, start, samplerStride_), nullptr, nullptr, table + slot);
            device_->CreateSampler(table + slot, written);
        }
        tables.entries.insert(tables.entries.end(), table, table + count);
        tables.tables.emplace(hash, *found);
        bump(counters_.samplerTables);
    }
    tables.lastOffset = *found;
    tables.lastCount  = count;
    handle            = heap->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<UINT64>(*found) * samplerStride_;
    return true;
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12Bindings::BindDrawSamplerTable(D3D12DrawTables& draw, const D3D12_SAMPLER_DESC* samplers, std::uint32_t count) const
{
    const auto start = draw.samplerHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT slot = 0; slot < count; ++slot)
    {
        const auto bit = std::uint64_t(1) << slot;
        if ((draw.samplerDescriptorMask & bit) && std::memcmp(&draw.samplerDescriptors[slot], &samplers[slot], sizeof(samplers[slot])) == 0)
        {
            bump(counters_.descriptorReuses);
            continue;
        }
        draw.samplerDescriptors[slot] = samplers[slot];
        draw.samplerDescriptorMask |= bit;
        auto handle = start;
        handle.ptr += static_cast<SIZE_T>(slot) * samplerStride_;
        Observe(detail::NativeDescriptorWrite::Kind::Sampler, descriptorIndex(handle, start, samplerStride_), nullptr, nullptr, &samplers[slot]);
        device_->CreateSampler(&samplers[slot], handle);
    }
    return draw.samplerHeap->GetGPUDescriptorHandleForHeapStart();
}

} // namespace rerevved::gpu

#endif
