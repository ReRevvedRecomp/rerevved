#pragma once

#include "gpu/d3d12/native_copy_recorder.h"
#include "gpu/plume/native_plume_formats.h"

#include <plume_render_interface.h>

#include <functional>

namespace rerevved::gpu
{

// The layout of each use. Plume names no shader stage for a read, so both read
// uses are SHADER_READ.
constexpr plume::RenderTextureLayout PlumeTextureLayout(NativeTextureUse use) noexcept
{
    switch (use)
    {
        case NativeTextureUse::Common:
            return plume::RenderTextureLayout::GENERAL;
        case NativeTextureUse::ColorTarget:
            return plume::RenderTextureLayout::COLOR_WRITE;
        case NativeTextureUse::DepthWrite:
            return plume::RenderTextureLayout::DEPTH_WRITE;
        case NativeTextureUse::ShaderRead:
        case NativeTextureUse::PixelShaderRead:
            return plume::RenderTextureLayout::SHADER_READ;
        case NativeTextureUse::CopySource:
            return plume::RenderTextureLayout::COPY_SOURCE;
        case NativeTextureUse::CopyDestination:
            return plume::RenderTextureLayout::COPY_DEST;
        case NativeTextureUse::Present:
            return plume::RenderTextureLayout::PRESENT;
    }
    return plume::RenderTextureLayout::GENERAL;
}

constexpr plume::RenderBufferAccessBits PlumeBufferAccess(NativeBufferUse use) noexcept
{
    return use == NativeBufferUse::CopyDestination ? plume::RenderBufferAccess::WRITE : plume::RenderBufferAccess::READ;
}

inline plume::RenderTexture* PlumeTextureOf(NativeTextureRef texture) noexcept
{
    return static_cast<plume::RenderTexture*>(texture.object);
}

inline plume::RenderBuffer* PlumeBufferOf(NativeBufferRef buffer) noexcept
{
    return static_cast<plume::RenderBuffer*>(buffer.object);
}

// A subresource past the first needs the copy's mip count to split the linear D3D12 index into mip and array slice;
// without it the copy is refused and Refusal names the first such copy. The list is then discarded, so onRefusal
// lets the frame recorder forget the layouts it declared.
class NativePlumeCopyRecorder final : public NativeCopyRecorder
{
public:
    explicit NativePlumeCopyRecorder(plume::RenderCommandList& list, std::function<void()> onRefusal = {})
    : list_(list)
    , onRefusal_(std::move(onRefusal))
    {
    }

    void TransitionTexture(NativeTextureRef texture, NativeTextureUse, NativeTextureUse after) override
    {
        list_.barriers(plume::RenderBarrierStage::ALL, plume::RenderTextureBarrier(PlumeTextureOf(texture), PlumeTextureLayout(after)));
    }

    void TransitionBuffer(NativeBufferRef buffer, NativeBufferUse, NativeBufferUse after) override
    {
        // The COPY stage selects COPY_DEST and COPY_SOURCE; ALL maps both to COMMON,
        // which cannot follow an earlier copy state inside one list.
        list_.barriers(plume::RenderBarrierStage::COPY, plume::RenderBufferBarrier(PlumeBufferOf(buffer), PlumeBufferAccess(after)));
    }

    void CopyBuffer(const NativeBufferCopy& copy) override
    {
        list_.copyBufferRegion(plume::RenderBufferReference(PlumeBufferOf(copy.destination), copy.destinationOffset), plume::RenderBufferReference(PlumeBufferOf(copy.source), copy.sourceOffset), copy.size);
    }

    void CopyBufferToTexture(const NativeBufferTextureCopy& copy) override
    {
        if (copy.subresource != 0 && copy.mipLevels == 0)
            return Refuse();
        list_.copyTextureRegion(Subresource(copy), Footprint(copy), copy.x, copy.y, 0);
    }

    void CopyTextureToBuffer(const NativeBufferTextureCopy& copy) override
    {
        if (copy.subresource != 0 && copy.mipLevels == 0)
            return Refuse();
        list_.copyTextureRegion(Footprint(copy), Subresource(copy));
    }

    void CopyTexture(const NativeTextureCopy& copy) override
    {
        list_.copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(PlumeTextureOf(copy.destination)), plume::RenderTextureCopyLocation::Subresource(PlumeTextureOf(copy.source)), copy.x, copy.y, 0);
    }

    const char* Refusal() const noexcept
    {
        return refusal_;
    }

private:
    void Refuse()
    {
        if (!refusal_)
            refusal_ = "texture subresource copy";
        if (onRefusal_)
            onRefusal_();
    }

    static plume::RenderTextureCopyLocation Subresource(const NativeBufferTextureCopy& copy) noexcept
    {
        const std::uint32_t mips = copy.mipLevels ? copy.mipLevels : 1;
        return plume::RenderTextureCopyLocation::Subresource(PlumeTextureOf(copy.texture), copy.subresource % mips, copy.subresource / mips);
    }

    static plume::RenderTextureCopyLocation Footprint(const NativeBufferTextureCopy& copy) noexcept
    {
        const auto& layout = copy.layout;
        // Plume takes the image extent from the footprint's size, so a copy that
        // names its true extent gives Vulkan a legal one for a small compressed mip.
        const std::uint32_t width  = copy.imageWidth ? copy.imageWidth : layout.width;
        const std::uint32_t height = copy.imageHeight ? copy.imageHeight : layout.height;
        return plume::RenderTextureCopyLocation::PlacedFootprint(PlumeBufferOf(copy.buffer), NativePlumeResourceFormat(layout.format), width, height, layout.depth, RowWidth(layout), layout.offset);
    }

    // Plume's row width is in texels where a D3D12 row pitch is in bytes.
    static std::uint32_t RowWidth(const NativeCopyLayout& layout) noexcept
    {
        const auto format = NativePlumeResourceFormat(layout.format);
        return layout.rowPitch / plume::RenderFormatSize(format) * plume::RenderFormatBlockWidth(format);
    }

    plume::RenderCommandList& list_;
    const char*               refusal_ = nullptr;
    std::function<void()>     onRefusal_;
};

} // namespace rerevved::gpu
