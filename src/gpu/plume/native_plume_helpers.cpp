#include "gpu/plume/native_plume_helpers.h"

#include "gpu/native_vulkan_parts.h"

#if defined(_WIN32)
#include <plume_d3d12.h>
#endif
#include <plume_vulkan.h>

namespace rerevved::gpu
{
namespace
{

#if defined(_WIN32)
#include "native_plume_helper_copy_pixel.h"
#include "native_plume_helper_copy_vertex.h"
#include "native_plume_helper_frame_resolve_multi.h"
#include "native_plume_helper_frame_resolve_single.h"
#include "native_plume_helper_gamma.h"
#include "native_plume_helper_guest_word_color_multi.h"
#include "native_plume_helper_guest_word_color_single.h"
#include "native_plume_helper_guest_word_depth_multi.h"
#include "native_plume_helper_guest_word_depth_single.h"
#include "native_plume_helper_surface_depth.h"
#endif

#if defined(REREVVED_NATIVE_HELPER_SPIRV)
// Texture tn binds as set 0 binding n and the constants b0 as set 1 binding 0, which the Vulkan
// pipeline layout below mirrors.
#include "native_plume_helper_copy_pixel_spirv.h"
#include "native_plume_helper_copy_vertex_spirv.h"
#include "native_plume_helper_frame_resolve_multi_spirv.h"
#include "native_plume_helper_frame_resolve_single_spirv.h"
#include "native_plume_helper_gamma_spirv.h"
#include "native_plume_helper_guest_word_color_multi_spirv.h"
#include "native_plume_helper_guest_word_color_single_spirv.h"
#include "native_plume_helper_guest_word_depth_multi_spirv.h"
#include "native_plume_helper_guest_word_depth_single_spirv.h"
#include "native_plume_helper_surface_depth_spirv.h"
#endif

} // namespace
} // namespace rerevved::gpu

namespace rerevved::gpu
{

using namespace plume;

namespace
{

constexpr std::size_t Index(NativePlumeHelperPass pass)
{
    return static_cast<std::size_t>(pass);
}

constexpr NativePlumeHelperPass kAllPasses[] = { NativePlumeHelperPass::Copy, NativePlumeHelperPass::Gamma, NativePlumeHelperPass::FrameResolve, NativePlumeHelperPass::GuestWordColor, NativePlumeHelperPass::GuestWordDepth, NativePlumeHelperPass::SurfaceDepth };

using Blob = NativePlumeHelperBlob;

template <std::size_t N>
constexpr Blob MakeBlob(const unsigned char (&bytes)[N], const char* entry)
{
    return { bytes, N, entry };
}

#if defined(REREVVED_NATIVE_HELPER_SPIRV)
Blob SpirvPixelBlob(NativePlumeHelperPass pass, bool multisample)
{
    switch (pass)
    {
        case NativePlumeHelperPass::Copy:
            return MakeBlob(kNativePlumeHelperCopyPixelSpirv, "copy_ps");
        case NativePlumeHelperPass::Gamma:
            return MakeBlob(kNativePlumeHelperGammaSpirv, "gamma_ps");
        case NativePlumeHelperPass::FrameResolve:
            return multisample ? MakeBlob(kNativePlumeHelperFrameResolveMultiSpirv, "resolve_frame") : MakeBlob(kNativePlumeHelperFrameResolveSingleSpirv, "resolve_frame");
        case NativePlumeHelperPass::GuestWordColor:
            return multisample ? MakeBlob(kNativePlumeHelperGuestWordColorMultiSpirv, "resolve_guest_words") : MakeBlob(kNativePlumeHelperGuestWordColorSingleSpirv, "resolve_guest_words");
        case NativePlumeHelperPass::GuestWordDepth:
            return multisample ? MakeBlob(kNativePlumeHelperGuestWordDepthMultiSpirv, "resolve_guest_words") : MakeBlob(kNativePlumeHelperGuestWordDepthSingleSpirv, "resolve_guest_words");
        case NativePlumeHelperPass::SurfaceDepth:
            return MakeBlob(kNativePlumeHelperSurfaceDepthSpirv, "convert_depth");
    }
    return {};
}
#endif

#if defined(_WIN32)
Blob PixelBlob(NativePlumeHelperPass pass, bool multisample)
{
    switch (pass)
    {
        case NativePlumeHelperPass::Copy:
            return MakeBlob(kNativePlumeHelperCopyPixelDxil, "copy_ps");
        case NativePlumeHelperPass::Gamma:
            return MakeBlob(kNativePlumeHelperGammaDxil, "gamma_ps");
        case NativePlumeHelperPass::FrameResolve:
            return multisample ? MakeBlob(kNativePlumeHelperFrameResolveMultiDxil, "resolve_frame") : MakeBlob(kNativePlumeHelperFrameResolveSingleDxil, "resolve_frame");
        case NativePlumeHelperPass::GuestWordColor:
            return multisample ? MakeBlob(kNativePlumeHelperGuestWordColorMultiDxil, "resolve_guest_words") : MakeBlob(kNativePlumeHelperGuestWordColorSingleDxil, "resolve_guest_words");
        case NativePlumeHelperPass::GuestWordDepth:
            return multisample ? MakeBlob(kNativePlumeHelperGuestWordDepthMultiDxil, "resolve_guest_words") : MakeBlob(kNativePlumeHelperGuestWordDepthSingleDxil, "resolve_guest_words");
        case NativePlumeHelperPass::SurfaceDepth:
            return MakeBlob(kNativePlumeHelperSurfaceDepthDxil, "convert_depth");
    }
    return {};
}
#endif

// Plume wraps a layout or pipeline even when creation failed; the native handle proves it.
bool LayoutUsable(const RenderPipelineLayout& layout)
{
    if (const auto* vulkan = dynamic_cast<const VulkanPipelineLayout*>(&layout))
        return vulkan->vk != VK_NULL_HANDLE;
#if defined(_WIN32)
    const auto* native = dynamic_cast<const D3D12PipelineLayout*>(&layout);
    return native && native->rootSignature;
#else
    return true;
#endif
}

// Plume wraps a Vulkan shader even when vkCreateShaderModule failed; the module proves it.
bool ShaderUsable(const RenderShader& shader)
{
    if (const auto* vulkan = dynamic_cast<const VulkanShader*>(&shader))
        return vulkan->vk != VK_NULL_HANDLE;
    return true;
}

bool PipelineUsable(const RenderPipeline& pipeline)
{
    if (const auto* vulkan = dynamic_cast<const VulkanGraphicsPipeline*>(&pipeline))
        return vulkan->vk != VK_NULL_HANDLE;
#if defined(_WIN32)
    const auto* native = dynamic_cast<const D3D12Pipeline*>(&pipeline);
    return native && native->isValid();
#else
    return true;
#endif
}

} // namespace

NativePlumeHelperBlob NativePlumeHelperVertexBlob(RenderShaderFormat format)
{
#if defined(_WIN32)
    if (format == RenderShaderFormat::DXIL)
        return MakeBlob(kNativePlumeHelperCopyVertexDxil, "copy_vs");
#endif
#if defined(REREVVED_NATIVE_HELPER_SPIRV)
    if (format == RenderShaderFormat::SPIRV)
        return MakeBlob(kNativePlumeHelperCopyVertexSpirv, "copy_vs");
#endif
    (void)format;
    return {};
}

NativePlumeHelperBlob NativePlumeHelperPixelBlob(NativePlumeHelperPass pass, bool multisample, RenderShaderFormat format)
{
    if (!NativePlumeHelperHasVariant(pass, multisample))
        return {};
#if defined(_WIN32)
    if (format == RenderShaderFormat::DXIL)
        return PixelBlob(pass, multisample);
#endif
#if defined(REREVVED_NATIVE_HELPER_SPIRV)
    if (format == RenderShaderFormat::SPIRV)
        return SpirvPixelBlob(pass, multisample);
#endif
    (void)pass;
    (void)multisample;
    (void)format;
    return {};
}

NativePlumeCreated<NativePlumeHelpers> NativePlumeHelpers::Create(RenderDevice& device, RenderShaderFormat shaderFormat)
{
#if defined(_WIN32)
    const bool spirv = shaderFormat == RenderShaderFormat::SPIRV && !dynamic_cast<D3D12Device*>(&device);
#else
    const bool spirv = shaderFormat == RenderShaderFormat::SPIRV;
#endif
#if defined(REREVVED_NATIVE_HELPER_SPIRV)
    static_assert(kNativeHelperSpirvBuilt, "the build defines the SPIR-V helper macro and the gate follows it");
#else
    if (spirv)
    {
        static_assert(!kNativeHelperSpirvBuilt, "the SPIR-V helper set needs its blob table");
        return { nullptr, kNativePlumeHelperSpirvMissing };
    }
#endif
    if (!spirv && shaderFormat != RenderShaderFormat::DXIL)
        return { nullptr, "helper shader format" };
#if defined(_WIN32)
    if (!spirv && !dynamic_cast<D3D12Device*>(&device))
        return { nullptr, "helper device backend" };
#else
    if (!spirv)
        return { nullptr, "helper device backend" };
#endif
    std::unique_ptr<NativePlumeHelpers> helpers(new NativePlumeHelpers(device));
    const RenderShaderFormat            blobFormat = spirv ? RenderShaderFormat::SPIRV : RenderShaderFormat::DXIL;
    const Blob                          vertex     = NativePlumeHelperVertexBlob(blobFormat);
    helpers->vertex_                               = device.createShader(vertex.data, vertex.size, vertex.entry, shaderFormat);
    if (!helpers->vertex_)
        return { nullptr, nullptr };
    if (!ShaderUsable(*helpers->vertex_))
        return { nullptr, "helper shader module" };
    for (const auto pass : kAllPasses)
    {
        for (const bool multisample : { false, true })
        {
            if (!NativePlumeHelperHasVariant(pass, multisample))
                continue;
            const Blob blob                            = NativePlumeHelperPixelBlob(pass, multisample, blobFormat);
            helpers->pixels_[Index(pass)][multisample] = device.createShader(blob.data, blob.size, blob.entry, shaderFormat);
            if (!helpers->pixels_[Index(pass)][multisample])
                return { nullptr, nullptr };
            if (!ShaderUsable(*helpers->pixels_[Index(pass)][multisample]))
                return { nullptr, "helper shader module" };
        }
        // D3D12 takes the textures as one table at t0 and the constants at b0 of space 0.
        // Vulkan binds each texture alone (their types differ) at set 0 binding n, and the
        // root constants are a set of their own, which must follow the regular sets: set 1.
        RenderDescriptorRange textureRanges[2];
        const std::uint32_t   textureCount = NativePlumeHelperTextureCount(pass);
        if (spirv)
        {
            for (std::uint32_t slot = 0; slot < textureCount; ++slot)
                textureRanges[slot] = RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, slot, 1);
        }
        else
        {
            textureRanges[0] = RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, textureCount);
        }
        const RenderDescriptorSetDesc  set(textureRanges, spirv ? textureCount : 1);
        const RenderRootDescriptorDesc constants{ 0, spirv ? 1U : 0U, RenderRootDescriptorType::CONSTANT_BUFFER };
        RenderPipelineLayoutDesc       desc;
        desc.descriptorSetDescs        = &set;
        desc.descriptorSetDescsCount   = 1;
        desc.rootDescriptorDescs       = NativePlumeHelperHasConstants(pass) ? &constants : nullptr;
        desc.rootDescriptorDescsCount  = NativePlumeHelperHasConstants(pass) ? 1 : 0;
        helpers->layouts_[Index(pass)] = device.createPipelineLayout(desc);
        if (!helpers->layouts_[Index(pass)] || !LayoutUsable(*helpers->layouts_[Index(pass)]))
            return { nullptr, "helper pipeline layout" };
    }
    return { std::move(helpers), nullptr };
}

const RenderShader* NativePlumeHelpers::Pixel(NativePlumeHelperPass pass, bool multisample) const
{
    return NativePlumeHelperHasVariant(pass, multisample) ? pixels_[Index(pass)][multisample].get() : nullptr;
}

const RenderPipelineLayout& NativePlumeHelpers::Layout(NativePlumeHelperPass pass) const
{
    return *layouts_[Index(pass)];
}

NativePlumeHelperPipeline NativePlumeHelpers::Pipeline(NativePlumeHelperPass pass, bool multisample, const NativePlumeHelperTarget& request)
{
    if (!NativePlumeHelperHasVariant(pass, multisample))
        return { nullptr, "helper variant" };
    RenderFormat       target = request.format;
    const RenderFormat fixed  = NativePlumeHelperFixedTarget(pass);
    if (fixed != RenderFormat::UNKNOWN)
        target = fixed;
    const PipelineKey key   = { static_cast<std::uint8_t>(pass), multisample, target };
    const auto        found = pipelines_.find(key);
    if (found != pipelines_.end())
        return { found->second.get(), nullptr };

    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout        = &Layout(pass);
    desc.vertexShader          = vertex_.get();
    desc.pixelShader           = Pixel(pass, multisample);
    desc.depthClipEnabled      = true;
    desc.cullMode              = RenderCullMode::NONE;
    desc.primitiveTopology     = RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.renderTargetCount     = 1;
    desc.renderTargetFormat[0] = target;
    desc.renderTargetBlend[0]  = RenderBlendDesc::Copy();
    auto created               = device_.createGraphicsPipeline(desc);
    if (!created || !PipelineUsable(*created))
        return { nullptr, "helper pipeline creation" };
    const RenderPipeline* result = created.get();
    pipelines_.emplace(key, std::move(created));
    return { result, nullptr };
}

} // namespace rerevved::gpu
