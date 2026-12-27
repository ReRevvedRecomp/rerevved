#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/d3d12/native_gameplay_shaders.h"
#include "gpu/native_executor.h"

namespace rerevved::gpu
{

constexpr NativeShaderFormat NativeShaderFormatFor(NativeApi api) noexcept
{
    return api == NativeApi::Vulkan ? NativeShaderFormat::Spirv : NativeShaderFormat::Dxil;
}

inline NativeShaderFormat SelectedNativeShaderFormat() noexcept
{
    return NativeShaderFormatFor(SelectedNativeApi());
}

// Pack loading fills only the requested shader format.
inline const std::shared_ptr<const std::vector<std::uint8_t>>& NativeCorpusVariantArtifact(const NativeCorpusVariant& variant) noexcept
{
    return variant.dxil ? variant.dxil : variant.spirv;
}

// The DXIL recipe path must reject SPIR-V-only shaders before DXIL validation.
inline bool NativeShaderIsSpirvOnly(const NativeGameplayShaderInterface& shader) noexcept
{
    return shader.vertexShaderDxil.empty() && !shader.vertexShaderSpirv.empty();
}

} // namespace rerevved::gpu
