#include "native_graphics_pipeline_desc.h"

#include "native_sample_coverage.h"

namespace rerevved::gpu
{

namespace
{

template <typename T>
void appendScalar(std::vector<std::uint8_t>& key, const T& value)
{
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    key.insert(key.end(), bytes, bytes + sizeof(value));
}

void appendBool(std::vector<std::uint8_t>& key, bool value)
{
    appendScalar(key, static_cast<std::uint8_t>(value ? 1 : 0));
}

void appendBlend(std::vector<std::uint8_t>& key, const NativeDrawReplayBlendState& blend)
{
    appendBool(key, blend.enabled);
    appendBool(key, blend.alphaToCoverage);
    appendBool(key, blend.logicOpEnabled);
    appendScalar(key, static_cast<std::uint8_t>(blend.sourceColor));
    appendScalar(key, static_cast<std::uint8_t>(blend.destinationColor));
    appendScalar(key, static_cast<std::uint8_t>(blend.colorOp));
    appendScalar(key, static_cast<std::uint8_t>(blend.sourceAlpha));
    appendScalar(key, static_cast<std::uint8_t>(blend.destinationAlpha));
    appendScalar(key, static_cast<std::uint8_t>(blend.alphaOp));
    appendScalar(key, blend.writeMask);
}

} // namespace

NativeGraphicsPipelineDesc MakeNativeGuestPipelineDesc(const NativeDrawReplayRecipe&                      recipe,
                                                       std::uint32_t                                      textureCount,
                                                       const std::array<NativeDrawReplayTargetFormat, 4>& slotFormats)
{
    NativeGraphicsPipelineDesc desc;
    desc.vertexShader          = recipe.vertexShaderBytes();
    desc.pixelShader           = recipe.pixelShaderBytes();
    desc.noPixelStage          = recipe.depthOnly;
    desc.vertexAttributeCount  = recipe.vertexAttributeCount;
    desc.textureCount          = textureCount;
    desc.sampleCount           = recipe.sampleCount;
    desc.rasterSampleMask      = NativeRasterSampleMask(recipe.schemaVersion, recipe.sampleCount, recipe.sampleMask);
    desc.cull                  = recipe.rasterizer.cull;
    desc.frontCounterClockwise = recipe.rasterizer.frontCounterClockwise;
    desc.depthClip             = recipe.rasterizer.depthClip;
    desc.multisampleRaster     = true;
    desc.depthEnabled          = recipe.depth.enabled;
    desc.depthWriteEnabled     = recipe.depth.writeEnabled;
    desc.depthCompare          = recipe.depth.compare;
    desc.stencilEnabled        = recipe.stencil.enabled;
    desc.stencilReadMask       = recipe.stencil.readMask;
    desc.stencilWriteMask      = recipe.stencil.writeMask;
    desc.stencilFront          = recipe.stencil.front;
    desc.stencilBack           = recipe.stencil.back;
    if (recipe.depth.enabled || recipe.stencil.enabled)
        desc.depthFormat = NativeDepthFormat::D24S8;
    desc.blend              = recipe.blend;
    desc.extraTargetCount   = recipe.extraTargetCount;
    desc.extraTargets       = recipe.extraTargets;
    desc.maskUnboundTargets = recipe.maskUnboundTargets;
    desc.renderTargetCount  = 4;
    for (std::size_t slot = 0; slot < slotFormats.size(); ++slot)
        desc.targetFormats[slot] = slotFormats[slot];
    return desc;
}

void AppendNativeGuestPipelineStateKey(std::vector<std::uint8_t>& key, const NativeDrawReplayRecipe& recipe, std::uint32_t textureCount)
{
    appendScalar(key, recipe.sampleMask);
    appendScalar(key, recipe.sampleCount);
    appendScalar(key, recipe.vertexAttributeCount);
    appendScalar(key, textureCount);
    appendScalar(key, static_cast<std::uint32_t>(recipe.targetFormat));
    appendBlend(key, recipe.blend);
    appendScalar(key, recipe.rasterizer.cull);
    appendBool(key, recipe.rasterizer.frontCounterClockwise);
    appendBool(key, recipe.rasterizer.depthClip);
    appendBool(key, recipe.depth.enabled);
    appendBool(key, recipe.depth.writeEnabled);
    appendScalar(key, recipe.depth.compare);
    appendBool(key, recipe.stencil.enabled);
    appendScalar(key, recipe.stencil.readMask);
    appendScalar(key, recipe.stencil.writeMask);
    for (const auto& face : { recipe.stencil.front, recipe.stencil.back })
    {
        appendScalar(key, face.compare);
        appendScalar(key, face.fail);
        appendScalar(key, face.depthFail);
        appendScalar(key, face.pass);
    }
    if (recipe.extraTargetCount)
    {
        appendScalar(key, recipe.extraTargetCount);
        for (const auto& extra : recipe.extraTargets)
        {
            appendScalar(key, static_cast<std::uint32_t>(extra.format));
            appendBlend(key, extra.blend);
        }
    }
    if (recipe.maskUnboundTargets)
        appendBool(key, true);
}

} // namespace rerevved::gpu
