// Generated from the Windows SDK 10.0.26100 d3d12.h ID3D12GraphicsCommandList declaration:
// every method forwards to the wrapped list after noting the call.
#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>

namespace rerevved::tests::recording
{

enum class Call : std::uint32_t
{
    Close,
    Reset,
    ClearState,
    DrawInstanced,
    DrawIndexedInstanced,
    Dispatch,
    CopyBufferRegion,
    CopyTextureRegion,
    CopyResource,
    CopyTiles,
    ResolveSubresource,
    IASetPrimitiveTopology,
    RSSetViewports,
    RSSetScissorRects,
    OMSetBlendFactor,
    OMSetStencilRef,
    SetPipelineState,
    ResourceBarrier,
    ExecuteBundle,
    SetDescriptorHeaps,
    SetComputeRootSignature,
    SetGraphicsRootSignature,
    SetComputeRootDescriptorTable,
    SetGraphicsRootDescriptorTable,
    SetComputeRoot32BitConstant,
    SetGraphicsRoot32BitConstant,
    SetComputeRoot32BitConstants,
    SetGraphicsRoot32BitConstants,
    SetComputeRootConstantBufferView,
    SetGraphicsRootConstantBufferView,
    SetComputeRootShaderResourceView,
    SetGraphicsRootShaderResourceView,
    SetComputeRootUnorderedAccessView,
    SetGraphicsRootUnorderedAccessView,
    IASetIndexBuffer,
    IASetVertexBuffers,
    SOSetTargets,
    OMSetRenderTargets,
    ClearDepthStencilView,
    ClearRenderTargetView,
    ClearUnorderedAccessViewUint,
    ClearUnorderedAccessViewFloat,
    DiscardResource,
    BeginQuery,
    EndQuery,
    ResolveQueryData,
    SetPredication,
    SetMarker,
    BeginEvent,
    EndEvent,
    ExecuteIndirect,
    Count
};

inline constexpr const char* kCallNames[] = {
    "Close",
    "Reset",
    "ClearState",
    "DrawInstanced",
    "DrawIndexedInstanced",
    "Dispatch",
    "CopyBufferRegion",
    "CopyTextureRegion",
    "CopyResource",
    "CopyTiles",
    "ResolveSubresource",
    "IASetPrimitiveTopology",
    "RSSetViewports",
    "RSSetScissorRects",
    "OMSetBlendFactor",
    "OMSetStencilRef",
    "SetPipelineState",
    "ResourceBarrier",
    "ExecuteBundle",
    "SetDescriptorHeaps",
    "SetComputeRootSignature",
    "SetGraphicsRootSignature",
    "SetComputeRootDescriptorTable",
    "SetGraphicsRootDescriptorTable",
    "SetComputeRoot32BitConstant",
    "SetGraphicsRoot32BitConstant",
    "SetComputeRoot32BitConstants",
    "SetGraphicsRoot32BitConstants",
    "SetComputeRootConstantBufferView",
    "SetGraphicsRootConstantBufferView",
    "SetComputeRootShaderResourceView",
    "SetGraphicsRootShaderResourceView",
    "SetComputeRootUnorderedAccessView",
    "SetGraphicsRootUnorderedAccessView",
    "IASetIndexBuffer",
    "IASetVertexBuffers",
    "SOSetTargets",
    "OMSetRenderTargets",
    "ClearDepthStencilView",
    "ClearRenderTargetView",
    "ClearUnorderedAccessViewUint",
    "ClearUnorderedAccessViewFloat",
    "DiscardResource",
    "BeginQuery",
    "EndQuery",
    "ResolveQueryData",
    "SetPredication",
    "SetMarker",
    "BeginEvent",
    "EndEvent",
    "ExecuteIndirect",
};

template <Call C>
struct CallTag
{
};

// Stats::Note(CallTag<C>, args...) sees each call before it is forwarded.
template <class Stats>
class ForwardingCommandList : public ID3D12GraphicsCommandList
{
public:
    ForwardingCommandList(ID3D12GraphicsCommandList* real, Stats* stats)
    : real_(real)
    , stats_(stats)
    {
        real_->AddRef();
    }

    ~ForwardingCommandList()
    {
        real_->Release();
    }

    ID3D12GraphicsCommandList* Real() const
    {
        return real_;
    }

    Stats* GetStats() const
    {
        return stats_;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) || riid == __uuidof(ID3D12CommandList) || riid == __uuidof(ID3D12GraphicsCommandList))
        {
            *object = static_cast<ID3D12GraphicsCommandList*>(this);
            AddRef();
            return S_OK;
        }
        // A Stats with Escaped() is told when a newer interface, whose calls
        // this wrapper does not observe, is requested; the bench has none.
        if constexpr (requires(Stats& stats) { stats.Escaped(); })
        {
            stats_->Escaped();
        }
        return real_->QueryInterface(riid, object);
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ++refs_;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto left = --refs_;
        if (!left)
            delete this;
        return left;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override
    {
        return real_->GetPrivateData(guid, size, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override
    {
        return real_->SetPrivateData(guid, size, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* data) override
    {
        return real_->SetPrivateDataInterface(guid, data);
    }

    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override
    {
        return real_->SetName(name);
    }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** device) override
    {
        return real_->GetDevice(riid, device);
    }

    D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE GetType() override
    {
        return real_->GetType();
    }

    HRESULT STDMETHODCALLTYPE Close() override
    {
        stats_->Note(CallTag<Call::Close>{});
        return real_->Close();
    }

    HRESULT STDMETHODCALLTYPE Reset(ID3D12CommandAllocator* pAllocator, ID3D12PipelineState* pInitialState) override
    {
        stats_->Note(CallTag<Call::Reset>{}, pAllocator, pInitialState);
        return real_->Reset(pAllocator, pInitialState);
    }

    void STDMETHODCALLTYPE ClearState(ID3D12PipelineState* pPipelineState) override
    {
        stats_->Note(CallTag<Call::ClearState>{}, pPipelineState);
        real_->ClearState(pPipelineState);
    }

    void STDMETHODCALLTYPE DrawInstanced(UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation) override
    {
        stats_->Note(CallTag<Call::DrawInstanced>{}, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
        real_->DrawInstanced(VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
    }

    void STDMETHODCALLTYPE DrawIndexedInstanced(UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation) override
    {
        stats_->Note(CallTag<Call::DrawIndexedInstanced>{}, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        real_->DrawIndexedInstanced(IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
    }

    void STDMETHODCALLTYPE Dispatch(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) override
    {
        stats_->Note(CallTag<Call::Dispatch>{}, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
        real_->Dispatch(ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
    }

    void STDMETHODCALLTYPE CopyBufferRegion(ID3D12Resource* pDstBuffer, UINT64 DstOffset, ID3D12Resource* pSrcBuffer, UINT64 SrcOffset, UINT64 NumBytes) override
    {
        stats_->Note(CallTag<Call::CopyBufferRegion>{}, pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, NumBytes);
        real_->CopyBufferRegion(pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, NumBytes);
    }

    void STDMETHODCALLTYPE CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION* pDst, UINT DstX, UINT DstY, UINT DstZ, const D3D12_TEXTURE_COPY_LOCATION* pSrc, const D3D12_BOX* pSrcBox) override
    {
        stats_->Note(CallTag<Call::CopyTextureRegion>{}, pDst, DstX, DstY, DstZ, pSrc, pSrcBox);
        real_->CopyTextureRegion(pDst, DstX, DstY, DstZ, pSrc, pSrcBox);
    }

    void STDMETHODCALLTYPE CopyResource(ID3D12Resource* pDstResource, ID3D12Resource* pSrcResource) override
    {
        stats_->Note(CallTag<Call::CopyResource>{}, pDstResource, pSrcResource);
        real_->CopyResource(pDstResource, pSrcResource);
    }

    void STDMETHODCALLTYPE CopyTiles(ID3D12Resource* pTiledResource, const D3D12_TILED_RESOURCE_COORDINATE* pTileRegionStartCoordinate, const D3D12_TILE_REGION_SIZE* pTileRegionSize, ID3D12Resource* pBuffer, UINT64 BufferStartOffsetInBytes, D3D12_TILE_COPY_FLAGS Flags) override
    {
        stats_->Note(CallTag<Call::CopyTiles>{}, pTiledResource, pTileRegionStartCoordinate, pTileRegionSize, pBuffer, BufferStartOffsetInBytes, Flags);
        real_->CopyTiles(pTiledResource, pTileRegionStartCoordinate, pTileRegionSize, pBuffer, BufferStartOffsetInBytes, Flags);
    }

    void STDMETHODCALLTYPE ResolveSubresource(ID3D12Resource* pDstResource, UINT DstSubresource, ID3D12Resource* pSrcResource, UINT SrcSubresource, DXGI_FORMAT Format) override
    {
        stats_->Note(CallTag<Call::ResolveSubresource>{}, pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
        real_->ResolveSubresource(pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
    }

    void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY PrimitiveTopology) override
    {
        stats_->Note(CallTag<Call::IASetPrimitiveTopology>{}, PrimitiveTopology);
        real_->IASetPrimitiveTopology(PrimitiveTopology);
    }

    void STDMETHODCALLTYPE RSSetViewports(UINT NumViewports, const D3D12_VIEWPORT* pViewports) override
    {
        stats_->Note(CallTag<Call::RSSetViewports>{}, NumViewports, pViewports);
        real_->RSSetViewports(NumViewports, pViewports);
    }

    void STDMETHODCALLTYPE RSSetScissorRects(UINT NumRects, const D3D12_RECT* pRects) override
    {
        stats_->Note(CallTag<Call::RSSetScissorRects>{}, NumRects, pRects);
        real_->RSSetScissorRects(NumRects, pRects);
    }

    void STDMETHODCALLTYPE OMSetBlendFactor(const FLOAT BlendFactor[4]) override
    {
        stats_->Note(CallTag<Call::OMSetBlendFactor>{}, BlendFactor);
        real_->OMSetBlendFactor(BlendFactor);
    }

    void STDMETHODCALLTYPE OMSetStencilRef(UINT StencilRef) override
    {
        stats_->Note(CallTag<Call::OMSetStencilRef>{}, StencilRef);
        real_->OMSetStencilRef(StencilRef);
    }

    void STDMETHODCALLTYPE SetPipelineState(ID3D12PipelineState* pPipelineState) override
    {
        stats_->Note(CallTag<Call::SetPipelineState>{}, pPipelineState);
        real_->SetPipelineState(pPipelineState);
    }

    void STDMETHODCALLTYPE ResourceBarrier(UINT NumBarriers, const D3D12_RESOURCE_BARRIER* pBarriers) override
    {
        stats_->Note(CallTag<Call::ResourceBarrier>{}, NumBarriers, pBarriers);
        real_->ResourceBarrier(NumBarriers, pBarriers);
    }

    void STDMETHODCALLTYPE ExecuteBundle(ID3D12GraphicsCommandList* pCommandList) override
    {
        stats_->Note(CallTag<Call::ExecuteBundle>{}, pCommandList);
        real_->ExecuteBundle(pCommandList);
    }

    void STDMETHODCALLTYPE SetDescriptorHeaps(UINT NumDescriptorHeaps, ID3D12DescriptorHeap* const* ppDescriptorHeaps) override
    {
        stats_->Note(CallTag<Call::SetDescriptorHeaps>{}, NumDescriptorHeaps, ppDescriptorHeaps);
        real_->SetDescriptorHeaps(NumDescriptorHeaps, ppDescriptorHeaps);
    }

    void STDMETHODCALLTYPE SetComputeRootSignature(ID3D12RootSignature* pRootSignature) override
    {
        stats_->Note(CallTag<Call::SetComputeRootSignature>{}, pRootSignature);
        real_->SetComputeRootSignature(pRootSignature);
    }

    void STDMETHODCALLTYPE SetGraphicsRootSignature(ID3D12RootSignature* pRootSignature) override
    {
        stats_->Note(CallTag<Call::SetGraphicsRootSignature>{}, pRootSignature);
        real_->SetGraphicsRootSignature(pRootSignature);
    }

    void STDMETHODCALLTYPE SetComputeRootDescriptorTable(UINT RootParameterIndex, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) override
    {
        stats_->Note(CallTag<Call::SetComputeRootDescriptorTable>{}, RootParameterIndex, BaseDescriptor);
        real_->SetComputeRootDescriptorTable(RootParameterIndex, BaseDescriptor);
    }

    void STDMETHODCALLTYPE SetGraphicsRootDescriptorTable(UINT RootParameterIndex, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) override
    {
        stats_->Note(CallTag<Call::SetGraphicsRootDescriptorTable>{}, RootParameterIndex, BaseDescriptor);
        real_->SetGraphicsRootDescriptorTable(RootParameterIndex, BaseDescriptor);
    }

    void STDMETHODCALLTYPE SetComputeRoot32BitConstant(UINT RootParameterIndex, UINT SrcData, UINT DestOffsetIn32BitValues) override
    {
        stats_->Note(CallTag<Call::SetComputeRoot32BitConstant>{}, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
        real_->SetComputeRoot32BitConstant(RootParameterIndex, SrcData, DestOffsetIn32BitValues);
    }

    void STDMETHODCALLTYPE SetGraphicsRoot32BitConstant(UINT RootParameterIndex, UINT SrcData, UINT DestOffsetIn32BitValues) override
    {
        stats_->Note(CallTag<Call::SetGraphicsRoot32BitConstant>{}, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
        real_->SetGraphicsRoot32BitConstant(RootParameterIndex, SrcData, DestOffsetIn32BitValues);
    }

    void STDMETHODCALLTYPE SetComputeRoot32BitConstants(UINT RootParameterIndex, UINT Num32BitValuesToSet, const void* pSrcData, UINT DestOffsetIn32BitValues) override
    {
        stats_->Note(CallTag<Call::SetComputeRoot32BitConstants>{}, RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues);
        real_->SetComputeRoot32BitConstants(RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues);
    }

    void STDMETHODCALLTYPE SetGraphicsRoot32BitConstants(UINT RootParameterIndex, UINT Num32BitValuesToSet, const void* pSrcData, UINT DestOffsetIn32BitValues) override
    {
        stats_->Note(CallTag<Call::SetGraphicsRoot32BitConstants>{}, RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues);
        real_->SetGraphicsRoot32BitConstants(RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues);
    }

    void STDMETHODCALLTYPE SetComputeRootConstantBufferView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
    {
        stats_->Note(CallTag<Call::SetComputeRootConstantBufferView>{}, RootParameterIndex, BufferLocation);
        real_->SetComputeRootConstantBufferView(RootParameterIndex, BufferLocation);
    }

    void STDMETHODCALLTYPE SetGraphicsRootConstantBufferView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
    {
        stats_->Note(CallTag<Call::SetGraphicsRootConstantBufferView>{}, RootParameterIndex, BufferLocation);
        real_->SetGraphicsRootConstantBufferView(RootParameterIndex, BufferLocation);
    }

    void STDMETHODCALLTYPE SetComputeRootShaderResourceView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
    {
        stats_->Note(CallTag<Call::SetComputeRootShaderResourceView>{}, RootParameterIndex, BufferLocation);
        real_->SetComputeRootShaderResourceView(RootParameterIndex, BufferLocation);
    }

    void STDMETHODCALLTYPE SetGraphicsRootShaderResourceView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
    {
        stats_->Note(CallTag<Call::SetGraphicsRootShaderResourceView>{}, RootParameterIndex, BufferLocation);
        real_->SetGraphicsRootShaderResourceView(RootParameterIndex, BufferLocation);
    }

    void STDMETHODCALLTYPE SetComputeRootUnorderedAccessView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
    {
        stats_->Note(CallTag<Call::SetComputeRootUnorderedAccessView>{}, RootParameterIndex, BufferLocation);
        real_->SetComputeRootUnorderedAccessView(RootParameterIndex, BufferLocation);
    }

    void STDMETHODCALLTYPE SetGraphicsRootUnorderedAccessView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
    {
        stats_->Note(CallTag<Call::SetGraphicsRootUnorderedAccessView>{}, RootParameterIndex, BufferLocation);
        real_->SetGraphicsRootUnorderedAccessView(RootParameterIndex, BufferLocation);
    }

    void STDMETHODCALLTYPE IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW* pView) override
    {
        stats_->Note(CallTag<Call::IASetIndexBuffer>{}, pView);
        real_->IASetIndexBuffer(pView);
    }

    void STDMETHODCALLTYPE IASetVertexBuffers(UINT StartSlot, UINT NumViews, const D3D12_VERTEX_BUFFER_VIEW* pViews) override
    {
        stats_->Note(CallTag<Call::IASetVertexBuffers>{}, StartSlot, NumViews, pViews);
        real_->IASetVertexBuffers(StartSlot, NumViews, pViews);
    }

    void STDMETHODCALLTYPE SOSetTargets(UINT StartSlot, UINT NumViews, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* pViews) override
    {
        stats_->Note(CallTag<Call::SOSetTargets>{}, StartSlot, NumViews, pViews);
        real_->SOSetTargets(StartSlot, NumViews, pViews);
    }

    void STDMETHODCALLTYPE OMSetRenderTargets(UINT NumRenderTargetDescriptors, const D3D12_CPU_DESCRIPTOR_HANDLE* pRenderTargetDescriptors, BOOL RTsSingleHandleToDescriptorRange, const D3D12_CPU_DESCRIPTOR_HANDLE* pDepthStencilDescriptor) override
    {
        stats_->Note(CallTag<Call::OMSetRenderTargets>{}, NumRenderTargetDescriptors, pRenderTargetDescriptors, RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor);
        real_->OMSetRenderTargets(NumRenderTargetDescriptors, pRenderTargetDescriptors, RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor);
    }

    void STDMETHODCALLTYPE ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE DepthStencilView, D3D12_CLEAR_FLAGS ClearFlags, FLOAT Depth, UINT8 Stencil, UINT NumRects, const D3D12_RECT* pRects) override
    {
        stats_->Note(CallTag<Call::ClearDepthStencilView>{}, DepthStencilView, ClearFlags, Depth, Stencil, NumRects, pRects);
        real_->ClearDepthStencilView(DepthStencilView, ClearFlags, Depth, Stencil, NumRects, pRects);
    }

    void STDMETHODCALLTYPE ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE RenderTargetView, const FLOAT ColorRGBA[4], UINT NumRects, const D3D12_RECT* pRects) override
    {
        stats_->Note(CallTag<Call::ClearRenderTargetView>{}, RenderTargetView, ColorRGBA, NumRects, pRects);
        real_->ClearRenderTargetView(RenderTargetView, ColorRGBA, NumRects, pRects);
    }

    void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap, D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, ID3D12Resource* pResource, const UINT Values[4], UINT NumRects, const D3D12_RECT* pRects) override
    {
        stats_->Note(CallTag<Call::ClearUnorderedAccessViewUint>{}, ViewGPUHandleInCurrentHeap, ViewCPUHandle, pResource, Values, NumRects, pRects);
        real_->ClearUnorderedAccessViewUint(ViewGPUHandleInCurrentHeap, ViewCPUHandle, pResource, Values, NumRects, pRects);
    }

    void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap, D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, ID3D12Resource* pResource, const FLOAT Values[4], UINT NumRects, const D3D12_RECT* pRects) override
    {
        stats_->Note(CallTag<Call::ClearUnorderedAccessViewFloat>{}, ViewGPUHandleInCurrentHeap, ViewCPUHandle, pResource, Values, NumRects, pRects);
        real_->ClearUnorderedAccessViewFloat(ViewGPUHandleInCurrentHeap, ViewCPUHandle, pResource, Values, NumRects, pRects);
    }

    void STDMETHODCALLTYPE DiscardResource(ID3D12Resource* pResource, const D3D12_DISCARD_REGION* pRegion) override
    {
        stats_->Note(CallTag<Call::DiscardResource>{}, pResource, pRegion);
        real_->DiscardResource(pResource, pRegion);
    }

    void STDMETHODCALLTYPE BeginQuery(ID3D12QueryHeap* pQueryHeap, D3D12_QUERY_TYPE Type, UINT Index) override
    {
        stats_->Note(CallTag<Call::BeginQuery>{}, pQueryHeap, Type, Index);
        real_->BeginQuery(pQueryHeap, Type, Index);
    }

    void STDMETHODCALLTYPE EndQuery(ID3D12QueryHeap* pQueryHeap, D3D12_QUERY_TYPE Type, UINT Index) override
    {
        stats_->Note(CallTag<Call::EndQuery>{}, pQueryHeap, Type, Index);
        real_->EndQuery(pQueryHeap, Type, Index);
    }

    void STDMETHODCALLTYPE ResolveQueryData(ID3D12QueryHeap* pQueryHeap, D3D12_QUERY_TYPE Type, UINT StartIndex, UINT NumQueries, ID3D12Resource* pDestinationBuffer, UINT64 AlignedDestinationBufferOffset) override
    {
        stats_->Note(CallTag<Call::ResolveQueryData>{}, pQueryHeap, Type, StartIndex, NumQueries, pDestinationBuffer, AlignedDestinationBufferOffset);
        real_->ResolveQueryData(pQueryHeap, Type, StartIndex, NumQueries, pDestinationBuffer, AlignedDestinationBufferOffset);
    }

    void STDMETHODCALLTYPE SetPredication(ID3D12Resource* pBuffer, UINT64 AlignedBufferOffset, D3D12_PREDICATION_OP Operation) override
    {
        stats_->Note(CallTag<Call::SetPredication>{}, pBuffer, AlignedBufferOffset, Operation);
        real_->SetPredication(pBuffer, AlignedBufferOffset, Operation);
    }

    void STDMETHODCALLTYPE SetMarker(UINT Metadata, const void* pData, UINT Size) override
    {
        stats_->Note(CallTag<Call::SetMarker>{}, Metadata, pData, Size);
        real_->SetMarker(Metadata, pData, Size);
    }

    void STDMETHODCALLTYPE BeginEvent(UINT Metadata, const void* pData, UINT Size) override
    {
        stats_->Note(CallTag<Call::BeginEvent>{}, Metadata, pData, Size);
        real_->BeginEvent(Metadata, pData, Size);
    }

    void STDMETHODCALLTYPE EndEvent() override
    {
        stats_->Note(CallTag<Call::EndEvent>{});
        real_->EndEvent();
    }

    void STDMETHODCALLTYPE ExecuteIndirect(ID3D12CommandSignature* pCommandSignature, UINT MaxCommandCount, ID3D12Resource* pArgumentBuffer, UINT64 ArgumentBufferOffset, ID3D12Resource* pCountBuffer, UINT64 CountBufferOffset) override
    {
        stats_->Note(CallTag<Call::ExecuteIndirect>{}, pCommandSignature, MaxCommandCount, pArgumentBuffer, ArgumentBufferOffset, pCountBuffer, CountBufferOffset);
        real_->ExecuteIndirect(pCommandSignature, MaxCommandCount, pArgumentBuffer, ArgumentBufferOffset, pCountBuffer, CountBufferOffset);
    }

private:
    ID3D12GraphicsCommandList* real_;
    Stats*                     stats_;
    ULONG                      refs_ = 1;
};

} // namespace rerevved::tests::recording
