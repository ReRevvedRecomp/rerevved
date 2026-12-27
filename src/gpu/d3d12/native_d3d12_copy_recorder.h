#pragma once

#if defined(_WIN32)

#include "native_backend_formats.h"
#include "native_copy_recorder.h"

#include <d3d12.h>

namespace rerevved::gpu
{

// The resource state of each use. ShaderRead is both shader-stage bits at
// once; PixelShaderRead is the pixel bit alone.
constexpr D3D12_RESOURCE_STATES D3D12TextureStates(NativeTextureUse use) noexcept
{
    switch (use)
    {
        case NativeTextureUse::Common:
            return D3D12_RESOURCE_STATE_COMMON;
        case NativeTextureUse::ColorTarget:
            return D3D12_RESOURCE_STATE_RENDER_TARGET;
        case NativeTextureUse::DepthWrite:
            return D3D12_RESOURCE_STATE_DEPTH_WRITE;
        case NativeTextureUse::ShaderRead:
            return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        case NativeTextureUse::PixelShaderRead:
            return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        case NativeTextureUse::CopySource:
            return D3D12_RESOURCE_STATE_COPY_SOURCE;
        case NativeTextureUse::CopyDestination:
            return D3D12_RESOURCE_STATE_COPY_DEST;
        case NativeTextureUse::Present:
            return D3D12_RESOURCE_STATE_PRESENT;
    }
    return D3D12_RESOURCE_STATE_COMMON;
}

constexpr D3D12_RESOURCE_STATES D3D12BufferStates(NativeBufferUse use) noexcept
{
    switch (use)
    {
        case NativeBufferUse::VertexConstant:
            return D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        case NativeBufferUse::Index:
            return D3D12_RESOURCE_STATE_INDEX_BUFFER;
        case NativeBufferUse::CopySource:
            return D3D12_RESOURCE_STATE_COPY_SOURCE;
        case NativeBufferUse::CopyDestination:
            return D3D12_RESOURCE_STATE_COPY_DEST;
    }
    return D3D12_RESOURCE_STATE_COMMON;
}

inline void RecordD3D12Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type       = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = { resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
    list->ResourceBarrier(1, &barrier);
}

inline void RecordD3D12Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, NativeTextureUse before, NativeTextureUse after)
{
    RecordD3D12Transition(list, texture, D3D12TextureStates(before), D3D12TextureStates(after));
}

inline void RecordD3D12Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* buffer, NativeBufferUse before, NativeBufferUse after)
{
    RecordD3D12Transition(list, buffer, D3D12BufferStates(before), D3D12BufferStates(after));
}

inline D3D12_PLACED_SUBRESOURCE_FOOTPRINT D3D12Footprint(const NativeCopyLayout& layout) noexcept
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    footprint.Offset    = layout.offset;
    footprint.Footprint = { NativeResourceFormatD3D12(layout.format), layout.width, layout.height, layout.depth, layout.rowPitch };
    return footprint;
}

inline NativeCopyLayout NativeCopyLayoutOf(const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint, NativeTextureFormat format) noexcept
{
    return { footprint.Offset, footprint.Footprint.Width, footprint.Footprint.Height, footprint.Footprint.Depth, footprint.Footprint.RowPitch, format };
}

inline ID3D12Resource* D3D12ResourceOf(NativeTextureRef texture) noexcept
{
    return static_cast<ID3D12Resource*>(texture.object);
}

inline ID3D12Resource* D3D12ResourceOf(NativeBufferRef buffer) noexcept
{
    return static_cast<ID3D12Resource*>(buffer.object);
}

class NativeD3D12CopyRecorder final : public NativeCopyRecorder
{
public:
    explicit NativeD3D12CopyRecorder(ID3D12GraphicsCommandList* list) noexcept
    : list_(list)
    {
    }

    void TransitionTexture(NativeTextureRef texture, NativeTextureUse before, NativeTextureUse after) override
    {
        RecordD3D12Transition(list_, D3D12ResourceOf(texture), before, after);
    }

    void TransitionBuffer(NativeBufferRef buffer, NativeBufferUse before, NativeBufferUse after) override
    {
        RecordD3D12Transition(list_, D3D12ResourceOf(buffer), before, after);
    }

    void CopyBuffer(const NativeBufferCopy& copy) override
    {
        list_->CopyBufferRegion(D3D12ResourceOf(copy.destination), copy.destinationOffset, D3D12ResourceOf(copy.source), copy.sourceOffset, copy.size);
    }

    void CopyBufferToTexture(const NativeBufferTextureCopy& copy) override
    {
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource        = D3D12ResourceOf(copy.texture);
        destination.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = copy.subresource;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource       = D3D12ResourceOf(copy.buffer);
        source.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = D3D12Footprint(copy.layout);
        list_->CopyTextureRegion(&destination, copy.x, copy.y, 0, &source, nullptr);
    }

    void CopyTextureToBuffer(const NativeBufferTextureCopy& copy) override
    {
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource       = D3D12ResourceOf(copy.buffer);
        destination.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = D3D12Footprint(copy.layout);
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource        = D3D12ResourceOf(copy.texture);
        source.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        source.SubresourceIndex = copy.subresource;
        list_->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    }

    void CopyTexture(const NativeTextureCopy& copy) override
    {
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = D3D12ResourceOf(copy.destination);
        destination.Type      = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = D3D12ResourceOf(copy.source);
        source.Type      = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list_->CopyTextureRegion(&destination, copy.x, copy.y, 0, &source, nullptr);
    }

private:
    ID3D12GraphicsCommandList* list_;
};

} // namespace rerevved::gpu

#endif
