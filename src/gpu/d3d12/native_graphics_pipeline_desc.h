#pragma once

#include "native_draw_replay.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace rerevved::gpu
{

enum class NativeDepthFormat : std::uint8_t
{
    D24S8,
};

enum class NativePrimitiveTopologyClass : std::uint8_t
{
    Triangle,
};

// Everything a native executor graphics pipeline is built from, free of any API type.
// Compare, stencil operation and cull values keep the replay recipe's numbering: comparison never=1..always=8,
// stencil operation keep=1..decrement=8, cull none=0, front=1, back=2.
struct NativeGraphicsPipelineDesc
{
    std::span<const std::uint8_t> vertexShader, pixelShader;
    // No pixel stage is bound; pixelShader is then ignored.
    bool noPixelStage = false;

    std::uint32_t                vertexAttributeCount = 0;
    std::uint32_t                textureCount         = 0;
    NativePrimitiveTopologyClass topology             = NativePrimitiveTopologyClass::Triangle;

    std::uint32_t sampleCount      = 1;
    std::uint32_t rasterSampleMask = 0xFFFFFFFFU;

    std::uint32_t cull                  = 0;
    bool          frontCounterClockwise = false;
    bool          depthClip             = true;
    bool          multisampleRaster     = false;

    bool          depthEnabled      = false;
    bool          depthWriteEnabled = false;
    std::uint32_t depthCompare      = 0;
    bool          stencilEnabled    = false;
    std::uint8_t  stencilReadMask   = 0;
    std::uint8_t  stencilWriteMask  = 0;

    NativeDrawReplayStencilState::Face stencilFront{ 0, 0, 0, 0 }, stencilBack{ 0, 0, 0, 0 };

    std::optional<NativeDepthFormat> depthFormat;

    // RT0's blend, which every slot repeats unless extra targets or masked
    // unbound slots make the blend independent per slot.
    NativeDrawReplayBlendState                 blend;
    std::uint8_t                               extraTargetCount = 0;
    std::array<NativeDrawReplayExtraTarget, 3> extraTargets{};
    bool                                       maskUnboundTargets = false;

    std::uint32_t                                              renderTargetCount = 0;
    std::array<std::optional<NativeDrawReplayTargetFormat>, 4> targetFormats{};
};

NativeGraphicsPipelineDesc MakeNativeGuestPipelineDesc(const NativeDrawReplayRecipe&                      recipe,
                                                       std::uint32_t                                      textureCount,
                                                       const std::array<NativeDrawReplayTargetFormat, 4>& slotFormats);

void AppendNativeGuestPipelineStateKey(std::vector<std::uint8_t>& key, const NativeDrawReplayRecipe& recipe, std::uint32_t textureCount);

} // namespace rerevved::gpu
