#pragma once

#include "native_draw_replay.h"
#include "native_frame_texture_key.h"
#include "native_renderer_d3d12.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

namespace rerevved::gpu
{

// A draw slot's views: three color helpers precede two bounded texture-register
// ranges, and three depth helpers follow. The two ranges use distinct register
// spaces but share one descriptor table, so each texture descriptor is duplicated.
constexpr std::size_t kDrawViewRegion = 2 * kNativeDrawReplayTextureSlots + 6;

// An owner's sampler heap of deduplicated draw tables. Entries are append-only
// while the tables live, so a recorded table stays valid through the owner's
// fence; prepareFrameCommandBatch starts over only after that wait.
struct FrameSamplerTables
{
    std::vector<D3D12_SAMPLER_DESC>                       entries;
    std::unordered_multimap<std::uint64_t, std::uint32_t> tables;
    std::uint32_t                                         lastOffset = 0, lastCount = 0;

    void clear()
    {
        entries.clear();
        tables.clear();
        lastOffset = lastCount = 0;
    }
};

struct FrameTextureTable
{
    std::uint32_t                                                              count = 0;
    std::array<std::uint64_t, kNativeDrawReplayTextureSlots>                   serials{};
    std::array<D3D12_SHADER_RESOURCE_VIEW_DESC, kNativeDrawReplayTextureSlots> views{};
    D3D12_GPU_DESCRIPTOR_HANDLE                                                gpu{};
    // What named each slot's resource when the table was written, and how many
    // of those slots the version store served. Valid only when the writing draw
    // uploaded nothing, so every slot still resolves to the table's resource.
    std::array<FrameTextureSlotKey, kNativeDrawReplayTextureSlots> keys{};
    std::array<void*, kNativeDrawReplayTextureSlots>               storedEntries{};
    std::uint32_t                                                  storedSlots = 0;
    bool                                                           keysValid   = false;
    std::uint64_t                                                  generation = 0, recording = 0;
};

struct D3D12DrawTables
{
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> samplerHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE                  viewCpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE                  viewGpu{};

    // The texture descriptors last written to these heaps, so a repeated
    // binding skips rewriting them. Resource serials are never reused, unlike
    // addresses; serial 0 marks a descriptor that must be rewritten.
    struct TextureDescriptor
    {
        std::uint64_t                   serial = 0;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    };

    std::array<TextureDescriptor, kNativeDrawReplayTextureSlots> textureDescriptors{};

    // The null cube view each descriptor position of the draw's view region
    // holds, when it holds one; any other write there forgets it.
    struct NullCubeView
    {
        DXGI_FORMAT   format  = DXGI_FORMAT_UNKNOWN;
        std::uint32_t mapping = 0, mipLevels = 0;
        bool          held                                  = false;
        bool          operator==(const NullCubeView&) const = default;
    };

    std::array<NullCubeView, kDrawViewRegion>                     nullCubeViews{};
    std::uint32_t                                                 textureDescriptorCount = 0;
    std::array<D3D12_SAMPLER_DESC, kNativeDrawReplayTextureSlots> samplerDescriptors{};
    std::uint64_t                                                 samplerDescriptorMask = 0;

    void forgetDescriptors()
    {
        textureDescriptors.fill({});
        nullCubeViews.fill({});
        textureDescriptorCount = 0;
        samplerDescriptorMask  = 0;
    }

    void resetTables()
    {
        forgetDescriptors();
        srvHeap.Reset();
        samplerHeap.Reset();
        viewCpu = {};
        viewGpu = {};
    }

    void detachTables()
    {
        forgetDescriptors();
        (void)srvHeap.Detach();
        (void)samplerHeap.Detach();
        viewCpu = {};
        viewGpu = {};
    }
};

inline void bindDrawHeaps(ID3D12GraphicsCommandList* commandList, const D3D12DrawTables& draw)
{
    if (!draw.srvHeap)
        return;
    ID3D12DescriptorHeap* heaps[] = { draw.srvHeap.Get(), draw.samplerHeap.Get() };
    commandList->SetDescriptorHeaps(2, heaps);
}

// One texture slot's view, resolved by the executor: its resource (held until
// written, as a later slot's version store trim may drop it), view and serial.
struct D3D12TextureView
{
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_SHADER_RESOURCE_VIEW_DESC        srv;
    std::uint64_t                          serial;
    UINT                                   mipLevels;
    bool                                   cube;
};

struct D3D12BindingCounters
{
    std::atomic<std::uint64_t>* heapCreations      = nullptr;
    std::atomic<std::uint64_t>* descriptorReuses   = nullptr;
    std::atomic<std::uint64_t>* samplerTableHits   = nullptr;
    std::atomic<std::uint64_t>* samplerTables      = nullptr;
    std::uint64_t*              textureViewReuses  = nullptr;
    std::uint64_t*              textureSrvWrites   = nullptr;
    std::uint64_t*              srvTableReuses     = nullptr;
    std::uint64_t*              textureSetMemoHits = nullptr;
};

class D3D12Bindings
{
public:
    D3D12Bindings(ID3D12Device* device, std::uint32_t viewStride, std::uint32_t samplerStride, bool skipNullCubeSrv, const D3D12BindingCounters& counters, const detail::NativeCommandListHook* tap);

    bool EnsureDrawHeaps(D3D12DrawTables& draw) const;

    void BindFrameRegion(D3D12DrawTables& draw, ID3D12DescriptorHeap* ownerViewHeap, std::size_t slot) const;

    D3D12_GPU_DESCRIPTOR_HANDLE BindTextureTable(D3D12DrawTables& draw, FrameTextureTable* recorded, const D3D12TextureView* views, std::uint32_t count, bool memoHit) const;

    bool BindFrameSamplerTable(FrameSamplerTables& tables, ID3D12DescriptorHeap* heap, std::size_t capacity, const D3D12_SAMPLER_DESC* samplers, std::uint32_t count, D3D12_GPU_DESCRIPTOR_HANDLE& handle) const;

    D3D12_GPU_DESCRIPTOR_HANDLE BindDrawSamplerTable(D3D12DrawTables& draw, const D3D12_SAMPLER_DESC* samplers, std::uint32_t count) const;

    void ObserveHelperView(const D3D12DrawTables& draw, D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* view) const;

private:
    void Observe(detail::NativeDescriptorWrite::Kind kind, std::uint32_t index, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* view, const D3D12_SAMPLER_DESC* sampler) const;

    ID3D12Device*                        device_;
    std::uint32_t                        viewStride_, samplerStride_;
    bool                                 skipNullCubeSrv_;
    D3D12BindingCounters                 counters_;
    const detail::NativeCommandListHook* tap_;
};

} // namespace rerevved::gpu
