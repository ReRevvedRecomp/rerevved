#pragma once

#include "gpu/d3d12/native_buffer_desc.h"
#include "gpu/d3d12/native_graphics_pipeline_desc.h"
#include "gpu/d3d12/native_texture_desc.h"

#include <plume_render_interface.h>

#include <cstdint>
#include <memory>

namespace rerevved::gpu
{

// A null object with no refusal is a device failure.
template <class T>
struct NativePlumeCreated
{
    std::unique_ptr<T> object;
    const char*        refusal = nullptr;
};

const char* NativePlumeTextureRefusal(const plume::RenderDeviceCapabilities& capabilities, const NativeTextureDesc& desc);

constexpr bool NativePlumeIsCube(const NativeTextureDesc& desc)
{
    return desc.arraySize == 6 && desc.width == desc.height;
}

// The texture starts in an unknown layout whatever the description's initial use says.
NativePlumeCreated<plume::RenderTexture> CreateNativePlumeTexture(plume::RenderDevice& device, const NativeTextureDesc& desc);

// Plume returns a wrapper even when the native allocation failed.
bool NativePlumeTextureUsable(const plume::RenderTexture& texture);

enum class NativePlumeViewKind
{
    Array,
    Cube,
};

NativePlumeCreated<plume::RenderTextureView> CreateNativePlumeCastView(plume::RenderDevice& device, const plume::RenderTexture& texture, const NativeTextureDesc& desc, NativeTextureFormat format, NativePlumeViewKind kind);

// Plume returns a wrapper even when the native creation failed.
bool NativePlumeViewUsable(const plume::RenderTextureView& view);

// The shader reads stencil from green. Vulkan supplies red, so a SPIR-V device remaps it to green and
// keeps alpha, since a constant one swizzle is not valid on every depth-stencil view.
NativePlumeCreated<plume::RenderTextureView> CreateNativePlumeStencilView(plume::RenderDevice& device, const plume::RenderTexture& texture, plume::RenderShaderFormat shaderFormat);

NativePlumeCreated<plume::RenderBuffer> CreateNativePlumeBuffer(plume::RenderDevice& device, const NativeBufferDesc& desc);

std::unique_ptr<plume::RenderPipelineLayout> CreateNativePlumeDrawLayout(plume::RenderDevice& device, std::uint32_t textureCount);

// The raw executor never sets a blend constant, so such a draw blends with (1, 1, 1, 1).
bool NativePlumeUsesBlendConstants(const NativeGraphicsPipelineDesc& desc);

const char* NativePlumeGraphicsPipelineRefusal(const plume::RenderDeviceCapabilities& capabilities, const NativeGraphicsPipelineDesc& desc);

// A blend on the constant color makes the pipeline take its constants from the command list, which holds
// (1, 1, 1, 1) until it sets them.
NativePlumeCreated<plume::RenderPipeline> CreateNativePlumeGraphicsPipeline(plume::RenderDevice& device, const plume::RenderPipelineLayout* layout, const plume::RenderShader* vertexShader, const plume::RenderShader* pixelShader, const NativeGraphicsPipelineDesc& desc);

struct NativePlumeSamplerDesc
{
    plume::RenderSamplerDesc desc;
    // Plume names only three border colors: any other border is refused as "sampler border color" when the
    // sampler uses it, and desc holds an approximation.
    const char* refusal = nullptr;
};

// Matches the raw executor's sampler: anisotropic for every nonzero value and
// maxLod used as given, so zero clamps to mip zero.
NativePlumeSamplerDesc MakeNativePlumeSamplerDesc(const NativeDrawReplaySampler& sampler);

plume::RenderSwizzle NativePlumeSwizzle(std::uint8_t value);

} // namespace rerevved::gpu
