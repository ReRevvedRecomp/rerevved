#include "gpu/plume/native_plume_objects.h"

#include "gpu/plume/native_plume_formats.h"

#include <algorithm>
#include <array>
#include <vector>

namespace rerevved::gpu
{

using namespace plume;

namespace
{

// The raw executor's list of guest-word view formats.
constexpr std::array<RenderFormat, 4> kGuestWordCasts{ RenderFormat::R32_UINT, RenderFormat::R8G8B8A8_UNORM, RenderFormat::R10G10B10A2_UNORM, RenderFormat::R16G16_FLOAT };

} // namespace

const char* NativePlumeTextureRefusal(const RenderDeviceCapabilities& capabilities, const NativeTextureDesc& desc)
{
    if (desc.castable && !capabilities.castableFormats)
        return RenderFeatureName(RenderFeature::CASTABLE_FORMATS);
    if (desc.alignment)
        return "texture placement alignment";
    const bool target = (desc.usage & (kNativeTextureColorTarget | kNativeTextureDepthTarget)) != 0;
    if (target && (desc.arraySize != 1 || desc.mipLevels != 1))
        return "render target array or mip chain";
    return nullptr;
}

NativePlumeCreated<RenderTexture> CreateNativePlumeTexture(RenderDevice& device, const NativeTextureDesc& desc)
{
    if (const char* refusal = NativePlumeTextureRefusal(device.getCapabilities(), desc))
        return { nullptr, refusal };
    const RenderFormat        format = NativePlumeResourceFormat(desc.format);
    const RenderMultisampling samples(desc.sampleCount);
    const RenderClearValue    clear = RenderClearValue::Color(RenderColor(desc.clearColor[0], desc.clearColor[1], desc.clearColor[2], desc.clearColor[3]), format);
    RenderTextureDesc         created;
    if (desc.usage & kNativeTextureDepthTarget)
        created = RenderTextureDesc::DepthTarget(desc.width, desc.height, format, samples);
    else if (desc.usage & kNativeTextureColorTarget)
        created = RenderTextureDesc::ColorTarget(desc.width, desc.height, format, samples, desc.hasClearColor ? &clear : nullptr);
    else
    {
        created               = RenderTextureDesc::Texture(RenderTextureDimension::TEXTURE_2D, desc.width, desc.height, 1, desc.mipLevels, desc.arraySize, format, NativePlumeIsCube(desc) ? RenderTextureFlag::CUBE : RenderTextureFlag::NONE);
        created.multisampling = samples;
    }
    if (desc.castable)
    {
        created.castableFormats      = kGuestWordCasts.data();
        created.castableFormatsCount = static_cast<std::uint32_t>(kGuestWordCasts.size());
    }
    auto texture = device.createTexture(created);
    if (!texture || !NativePlumeTextureUsable(*texture))
        return { nullptr, nullptr };
    return { std::move(texture), nullptr };
}

bool NativePlumeTextureUsable(const RenderTexture& texture)
{
    return texture.isValid();
}

NativePlumeCreated<RenderTextureView> CreateNativePlumeCastView(RenderDevice& device, const RenderTexture& texture, const NativeTextureDesc& desc, NativeTextureFormat format, NativePlumeViewKind kind)
{
    const RenderFormat view = NativePlumeResourceFormat(format);
    if (format != desc.format && std::find(kGuestWordCasts.begin(), kGuestWordCasts.end(), view) == kGuestWordCasts.end())
        return { nullptr, "castable view format" };
    if (!device.getCapabilities().castableFormats)
        return { nullptr, RenderFeatureName(RenderFeature::CASTABLE_FORMATS) };
    if (kind == NativePlumeViewKind::Cube && !NativePlumeIsCube(desc))
        return { nullptr, "cube view of a non-cube texture" };
    RenderTextureViewDesc viewDesc = kind == NativePlumeViewKind::Cube ? RenderTextureViewDesc::TextureCube(view) : RenderTextureViewDesc::Texture2D(view);
    auto                  created  = texture.createTextureView(viewDesc);
    if (!created || !NativePlumeViewUsable(*created))
        return { nullptr, "texture view creation" };
    return { std::move(created), nullptr };
}

bool NativePlumeViewUsable(const RenderTextureView& view)
{
    return view.isValid();
}

NativePlumeCreated<RenderTextureView> CreateNativePlumeStencilView(RenderDevice& device, const RenderTexture& texture, RenderShaderFormat shaderFormat)
{
    if (!device.getCapabilities().stencilView)
        return { nullptr, RenderFeatureName(RenderFeature::STENCIL_VIEW) };
    RenderTextureViewDesc view = RenderTextureViewDesc::Texture2D(NativePlumeResourceFormat(NativeTextureFormat::Depth24Stencil8));
    view.stencilPlane          = true;
    if (shaderFormat == RenderShaderFormat::SPIRV)
        view.componentMapping = RenderComponentMapping(RenderSwizzle::ZERO, RenderSwizzle::R, RenderSwizzle::ZERO, RenderSwizzle::IDENTITY);
    auto created = texture.createTextureView(view);
    if (!created || !NativePlumeViewUsable(*created))
        return { nullptr, "texture view creation" };
    return { std::move(created), nullptr };
}

NativePlumeCreated<RenderBuffer> CreateNativePlumeBuffer(RenderDevice& device, const NativeBufferDesc& desc)
{
    RenderBufferFlags flags = RenderBufferFlag::NONE;
    if (desc.usage & kNativeBufferVertex)
        flags |= RenderBufferFlag::VERTEX;
    if (desc.usage & kNativeBufferIndex)
        flags |= RenderBufferFlag::INDEX;
    if (desc.usage & kNativeBufferConstant)
        flags |= RenderBufferFlag::CONSTANT;
    switch (desc.memory)
    {
        case NativeBufferMemory::Upload:
            return { device.createBuffer(RenderBufferDesc::UploadBuffer(desc.size, flags)), nullptr };
        case NativeBufferMemory::Readback:
            return { device.createBuffer(RenderBufferDesc::ReadbackBuffer(desc.size, flags)), nullptr };
        case NativeBufferMemory::DeviceLocal:
        default:
            return { device.createBuffer(RenderBufferDesc::DefaultBuffer(desc.size, flags)), nullptr };
    }
}

std::unique_ptr<RenderPipelineLayout> CreateNativePlumeDrawLayout(RenderDevice& device, std::uint32_t textureCount)
{
    const RenderDescriptorRange    textureRange(RenderDescriptorRangeType::TEXTURE, 0, textureCount);
    const RenderDescriptorRange    samplerRange(RenderDescriptorRangeType::SAMPLER, 0, textureCount);
    const RenderRootDescriptorDesc roots[3] = { { 0, 4, RenderRootDescriptorType::CONSTANT_BUFFER }, { 1, 4, RenderRootDescriptorType::CONSTANT_BUFFER }, { 2, 4, RenderRootDescriptorType::CONSTANT_BUFFER } };
    // Plume gives set N register space N. On Vulkan the root descriptors are
    // the dynamic buffers of set 4, which Plume pads with empty sets when no
    // textures are bound.
    const RenderDescriptorSetDesc sets[4] = { { &textureRange, 1 }, { nullptr, 0 }, { &textureRange, 1 }, { &samplerRange, 1 } };
    RenderPipelineLayoutDesc      desc;
    desc.descriptorSetDescs       = textureCount ? sets : nullptr;
    desc.descriptorSetDescsCount  = textureCount ? 4 : 0;
    desc.rootDescriptorDescs      = roots;
    desc.rootDescriptorDescsCount = 3;
    desc.allowInputLayout         = true;
    return device.createPipelineLayout(desc);
}

namespace
{

bool PartialSampleMask(const NativeGraphicsPipelineDesc& desc)
{
    const std::uint32_t fullMask = desc.sampleCount >= 32 ? 0xFFFFFFFFU : (1U << desc.sampleCount) - 1U;
    return (desc.rasterSampleMask & fullMask) != fullMask;
}

} // namespace

bool NativePlumeUsesBlendConstants(const NativeGraphicsPipelineDesc& desc)
{
    const auto blends = NativeDrawReplayPsoBlends(desc.blend, desc.extraTargetCount, desc.extraTargets, desc.maskUnboundTargets);
    const auto uses   = [](NativeDrawReplayBlendFactor factor)
    {
        return factor == NativeDrawReplayBlendFactor::BlendFactor || factor == NativeDrawReplayBlendFactor::InverseBlendFactor;
    };
    const std::uint32_t bound = std::min<std::uint32_t>({ desc.renderTargetCount, static_cast<std::uint32_t>(desc.targetFormats.size()), RenderGraphicsPipelineDesc::MaxRenderTargets });
    for (std::uint32_t index = 0; index < bound; ++index)
    {
        const auto& blend = blends.slots[index];
        if (blend.enabled && (uses(blend.sourceColor) || uses(blend.destinationColor) || uses(blend.sourceAlpha) || uses(blend.destinationAlpha)))
            return true;
    }
    return false;
}

const char* NativePlumeGraphicsPipelineRefusal(const RenderDeviceCapabilities& capabilities, const NativeGraphicsPipelineDesc& desc)
{
    if (PartialSampleMask(desc) && !capabilities.sampleMaskSupported)
        return RenderFeatureName(RenderFeature::SAMPLE_MASK);
    if (NativePlumeUsesBlendConstants(desc) && !capabilities.dynamicBlendConstants)
        return RenderFeatureName(RenderFeature::DYNAMIC_BLEND_CONSTANTS);
    return nullptr;
}

NativePlumeCreated<RenderPipeline> CreateNativePlumeGraphicsPipeline(RenderDevice& device, const RenderPipelineLayout* layout, const RenderShader* vertexShader, const RenderShader* pixelShader, const NativeGraphicsPipelineDesc& desc)
{
    if (const char* refusal = NativePlumeGraphicsPipelineRefusal(device.getCapabilities(), desc))
        return { nullptr, refusal };

    std::vector<RenderInputElement> elements;
    for (std::uint32_t attribute = 0; attribute < desc.vertexAttributeCount; ++attribute)
        elements.emplace_back("TEXCOORD", attribute, attribute, RenderFormat::R32G32B32A32_FLOAT, 0, attribute * 16);
    const RenderInputSlot slot(0, desc.vertexAttributeCount * 16);

    // multisampleRaster is not carried: D3D12 reads it for line anti-aliasing only and
    // these pipelines draw triangles.
    RenderGraphicsPipelineDesc out;
    out.pipelineLayout                 = layout;
    out.vertexShader                   = vertexShader;
    out.pixelShader                    = desc.noPixelStage ? nullptr : pixelShader;
    out.depthEnabled                   = desc.depthEnabled;
    out.depthWriteEnabled              = desc.depthWriteEnabled;
    out.depthFunction                  = static_cast<RenderComparisonFunction>(desc.depthCompare);
    out.depthClipEnabled               = desc.depthClip;
    out.stencilEnabled                 = desc.stencilEnabled;
    out.stencilReadMask                = desc.stencilReadMask;
    out.stencilWriteMask               = desc.stencilWriteMask;
    out.dynamicStencilReferenceEnabled = true;
    const auto face                    = [](const NativeDrawReplayStencilState::Face& value)
    {
        RenderStencilFaceDesc result;
        result.failOp          = static_cast<RenderStencilOp>(value.fail);
        result.depthFailOp     = static_cast<RenderStencilOp>(value.depthFail);
        result.passOp          = static_cast<RenderStencilOp>(value.pass);
        result.compareFunction = static_cast<RenderComparisonFunction>(value.compare);
        return result;
    };
    out.stencilFrontFace       = face(desc.stencilFront);
    out.stencilBackFace        = face(desc.stencilBack);
    out.multisampling          = RenderMultisampling(std::max<std::uint32_t>(desc.sampleCount, 1));
    out.alphaToCoverageEnabled = desc.blend.alphaToCoverage;
    out.primitiveTopology      = RenderPrimitiveTopology::TRIANGLE_LIST;
    out.cullMode               = static_cast<RenderCullMode>(desc.cull + 1);
    out.frontFace              = desc.frontCounterClockwise ? RenderFrontFace::COUNTER_CLOCKWISE : RenderFrontFace::CLOCKWISE;
    out.renderTargetCount      = desc.renderTargetCount;
    if (PartialSampleMask(desc))
        out.sampleMask = desc.rasterSampleMask;
    out.dynamicBlendConstantsEnabled = NativePlumeUsesBlendConstants(desc);

    const auto          blends = NativeDrawReplayPsoBlends(desc.blend, desc.extraTargetCount, desc.extraTargets, desc.maskUnboundTargets);
    const std::uint32_t bound  = std::min<std::uint32_t>({ desc.renderTargetCount, static_cast<std::uint32_t>(desc.targetFormats.size()), RenderGraphicsPipelineDesc::MaxRenderTargets });
    for (std::uint32_t index = 0; index < bound; ++index)
    {
        out.renderTargetFormat[index] = desc.targetFormats[index] ? NativePlumeTargetFormat(*desc.targetFormats[index]) : RenderFormat::UNKNOWN;
        const auto& blend             = blends.slots[index];
        auto&       target            = out.renderTargetBlend[index];
        target.blendEnabled           = blend.enabled;
        target.srcBlend               = NativePlumeBlendFactor(blend.sourceColor);
        target.dstBlend               = NativePlumeBlendFactor(blend.destinationColor);
        target.blendOp                = NativePlumeBlendOp(blend.colorOp);
        target.srcBlendAlpha          = NativePlumeBlendFactor(blend.sourceAlpha);
        target.dstBlendAlpha          = NativePlumeBlendFactor(blend.destinationAlpha);
        target.blendOpAlpha           = NativePlumeBlendOp(blend.alphaOp);
        target.renderTargetWriteMask  = blend.writeMask;
    }
    out.depthTargetFormat  = desc.depthFormat ? NativePlumeDepthFormat(*desc.depthFormat) : RenderFormat::UNKNOWN;
    out.inputSlots         = &slot;
    out.inputSlotsCount    = 1;
    out.inputElements      = elements.data();
    out.inputElementsCount = static_cast<std::uint32_t>(elements.size());
    return { device.createGraphicsPipeline(out), nullptr };
}

NativePlumeSamplerDesc MakeNativePlumeSamplerDesc(const NativeDrawReplaySampler& sampler)
{
    NativePlumeSamplerDesc result;
    auto&                  desc = result.desc;
    desc.minFilter              = sampler.minLinear ? RenderFilter::LINEAR : RenderFilter::NEAREST;
    desc.magFilter              = sampler.magLinear ? RenderFilter::LINEAR : RenderFilter::NEAREST;
    desc.mipmapMode             = sampler.mipLinear ? RenderMipmapMode::LINEAR : RenderMipmapMode::NEAREST;
    desc.addressU               = static_cast<RenderTextureAddressMode>(sampler.address[0]);
    desc.addressV               = static_cast<RenderTextureAddressMode>(sampler.address[1]);
    desc.addressW               = static_cast<RenderTextureAddressMode>(sampler.address[2]);
    desc.mipLODBias             = sampler.mipBias;
    desc.anisotropyEnabled      = sampler.anisotropy != 0;
    desc.maxAnisotropy          = sampler.anisotropy != 0 ? 1U << (sampler.anisotropy - 1) : 1;
    desc.minLOD                 = sampler.minLod;
    desc.maxLOD                 = sampler.maxLod;
    const auto& border          = sampler.border;
    if (border[0] == 0.0F && border[1] == 0.0F && border[2] == 0.0F && border[3] == 0.0F)
        desc.borderColor = RenderBorderColor::TRANSPARENT_BLACK;
    else if (border[0] == 0.0F && border[1] == 0.0F && border[2] == 0.0F && border[3] == 1.0F)
        desc.borderColor = RenderBorderColor::OPAQUE_BLACK;
    else if (border[0] == 1.0F && border[1] == 1.0F && border[2] == 1.0F && border[3] == 1.0F)
        desc.borderColor = RenderBorderColor::OPAQUE_WHITE;
    else
    {
        result.refusal   = "sampler border color";
        desc.borderColor = border[0] >= 0.5F ? RenderBorderColor::OPAQUE_WHITE : (border[3] >= 0.5F ? RenderBorderColor::OPAQUE_BLACK : RenderBorderColor::TRANSPARENT_BLACK);
    }
    return result;
}

RenderSwizzle NativePlumeSwizzle(std::uint8_t value)
{
    switch (value)
    {
        case 4:
            return RenderSwizzle::ZERO;
        case 5:
            return RenderSwizzle::ONE;
        default:
            return static_cast<RenderSwizzle>(static_cast<int>(RenderSwizzle::R) + value);
    }
}

} // namespace rerevved::gpu
