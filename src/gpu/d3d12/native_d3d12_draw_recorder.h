#pragma once

#include "native_frame_recorder.h"

#include <d3d12.h>

namespace rerevved::gpu
{

struct NativeD3D12TargetKey
{
    std::uint64_t firstTarget = 0, depthStencil = 0;
    std::uint32_t count                                         = 0;
    bool          operator==(const NativeD3D12TargetKey&) const = default;
};

// What the draws recorded so far left set on one open list. The list's owner resets it wherever the list can change
// without a recorder: opening, any other command that sets graphics state, and a descriptor heap change.
// A recorder given the state skips a set whose value equals the tracked one.
struct NativeD3D12ListState
{
    NativeTracked<NativeViewKey>                viewport;
    NativeTracked<NativeRectKey>                scissor;
    NativeTracked<const void*>                  rootSignature, pipeline;
    NativeTracked<std::uint32_t>                stencil;
    bool                                        topology = false;
    NativeTracked<NativeVertexKey>              vertex, index;
    std::array<NativeTracked<std::uint64_t>, 3> cbv;
    NativeTracked<std::uint64_t>                textureTable, samplerTable;
    NativeTracked<NativeD3D12TargetKey>         targets;

    void Reset()
    {
        *this = NativeD3D12ListState{};
    }

    void InvalidateRootArguments()
    {
        for (auto& slot : cbv)
            slot.Reset();
        textureTable.Reset();
        samplerTable.Reset();
    }
};

template <class List>
class NativeD3D12DrawRecorderOf final : public NativeDrawRecorder
{
public:
    struct Objects
    {
        List*                              list          = nullptr;
        ID3D12RootSignature*               rootSignature = nullptr;
        ID3D12PipelineState*               pipeline      = nullptr;
        const D3D12_CPU_DESCRIPTOR_HANDLE* renderTargets = nullptr;
        UINT                               targetCount   = 0;
        const D3D12_CPU_DESCRIPTOR_HANDLE* depthStencil  = nullptr;
        D3D12_GPU_DESCRIPTOR_HANDLE        textureTable{};
        D3D12_GPU_DESCRIPTOR_HANDLE        samplerTable{};
        NativeD3D12ListState*              state   = nullptr;
        NativeBindSkips*                   skipped = nullptr;
    };

    explicit NativeD3D12DrawRecorderOf(const Objects& objects)
    : o_(objects)
    {
    }

    void BindTarget(std::uint32_t, bool depth) override
    {
        const D3D12_CPU_DESCRIPTOR_HANDLE* const stencil = depth ? o_.depthStencil : nullptr;
        if (o_.state)
        {
            // A bind of the same targets leaves the other state alone; a change
            // from known targets drops the viewport and scissor too, as the
            // targets of a backend may.
            const NativeD3D12TargetKey key{ o_.renderTargets ? o_.renderTargets->ptr : 0, stencil ? stencil->ptr : 0, o_.targetCount };
            auto&                      tracked = o_.state->targets;
            if (tracked.valid && !(tracked.value == key))
            {
                o_.state->viewport.Reset();
                o_.state->scissor.Reset();
            }
            tracked.Set(key, true);
        }
        o_.list->OMSetRenderTargets(o_.targetCount, o_.renderTargets, FALSE, stencil);
    }

    void SetViewport(const NativeRecordViewport& viewport) override
    {
        if (o_.state && Skipped(o_.state->viewport, NativeViewKey{ { viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height, viewport.MinDepth, viewport.MaxDepth } }, NativeBindKind::Viewport))
            return;
        const D3D12_VIEWPORT value{ viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height, viewport.MinDepth, viewport.MaxDepth };
        o_.list->RSSetViewports(1, &value);
    }

    void SetScissor(const NativeRecordRect& scissor) override
    {
        if (o_.state && Skipped(o_.state->scissor, NativeRectKey{ { scissor.left, scissor.top, scissor.right, scissor.bottom } }, NativeBindKind::Scissor))
            return;
        const D3D12_RECT value{ scissor.left, scissor.top, scissor.right, scissor.bottom };
        o_.list->RSSetScissorRects(1, &value);
    }

    void SetLayout(std::uint32_t) override
    {
        if (o_.state)
        {
            if (Skipped(o_.state->rootSignature, static_cast<const void*>(o_.rootSignature), NativeBindKind::RootSignature))
                return;
            o_.state->InvalidateRootArguments();
        }
        o_.list->SetGraphicsRootSignature(o_.rootSignature);
    }

    std::uint32_t PipelineOf(const NativeDrawPlan& draw) const override
    {
        return draw.rawPipeline;
    }

    void SetPipeline(const NativeDrawPlan&) override
    {
        if (o_.state && Skipped(o_.state->pipeline, static_cast<const void*>(o_.pipeline), NativeBindKind::Pipeline))
            return;
        o_.list->SetPipelineState(o_.pipeline);
    }

    void SetStencil(std::uint32_t reference) override
    {
        if (o_.state && Skipped(o_.state->stencil, reference, NativeBindKind::StencilRef))
            return;
        o_.list->OMSetStencilRef(reference);
    }

    void SetTopology() override
    {
        if (o_.state)
        {
            if (o_.state->topology)
            {
                CountSkip(NativeBindKind::Topology);
                return;
            }
            o_.state->topology = true;
        }
        o_.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }

    void SetVertex(const NativeDrawPlan& draw) override
    {
        if (o_.state && Skipped(o_.state->vertex, NativeVertexKey{ draw.vertex.offset, draw.vertex.size, draw.vertexStride }, NativeBindKind::VertexBuffer))
            return;
        D3D12_VERTEX_BUFFER_VIEW view{};
        view.BufferLocation = draw.vertex.offset;
        view.SizeInBytes    = static_cast<UINT>(draw.vertex.size);
        view.StrideInBytes  = draw.vertexStride;
        o_.list->IASetVertexBuffers(0, 1, &view);
    }

    void SetIndex(const NativeDrawPlan& draw) override
    {
        if (o_.state && Skipped(o_.state->index, NativeVertexKey{ draw.index.offset, draw.index.size, 0 }, NativeBindKind::IndexBuffer))
            return;
        D3D12_INDEX_BUFFER_VIEW view{};
        view.BufferLocation = draw.index.offset;
        view.SizeInBytes    = static_cast<UINT>(draw.index.size);
        view.Format         = DXGI_FORMAT_R32_UINT;
        o_.list->IASetIndexBuffer(&view);
    }

    void SetConstants(std::uint32_t slot, const NativeUploadRef& where) override
    {
        if (o_.state && Skipped(o_.state->cbv[slot], where.offset, static_cast<NativeBindKind>(static_cast<std::uint32_t>(NativeBindKind::CbvVertex) + slot)))
            return;
        o_.list->SetGraphicsRootConstantBufferView(slot, where.offset);
    }

    void SetTables(const NativeDrawPlan&) override
    {
        if (!(o_.state && Skipped(o_.state->textureTable, o_.textureTable.ptr, NativeBindKind::TextureTable)))
            o_.list->SetGraphicsRootDescriptorTable(3, o_.textureTable);
        if (!(o_.state && Skipped(o_.state->samplerTable, o_.samplerTable.ptr, NativeBindKind::SamplerTable)))
            o_.list->SetGraphicsRootDescriptorTable(4, o_.samplerTable);
    }

    void Draw(const NativeDrawPlan& draw) override
    {
        if (draw.indexed)
            o_.list->DrawIndexedInstanced(draw.indexCount, 1, 0, 0, 0);
        else
            o_.list->DrawInstanced(3, 1, 0, 0);
    }

private:
    void CountSkip(NativeBindKind kind)
    {
        if (o_.skipped)
            ++(*o_.skipped)[static_cast<std::size_t>(kind)];
    }

    template <class T>
    bool Skipped(NativeTracked<T>& tracked, const T& next, NativeBindKind kind)
    {
        if (tracked.Set(next, true))
            return false;
        CountSkip(kind);
        return true;
    }

    Objects o_;
};

using NativeD3D12DrawRecorder = NativeD3D12DrawRecorderOf<ID3D12GraphicsCommandList>;

} // namespace rerevved::gpu
