#pragma once

#include "gpu/native_executor.h"
#include "gpu/plume/native_plume_objects.h"

#include <plume_render_interface.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <tuple>

namespace rerevved::gpu
{

constexpr plume::RenderShaderFormat NativePlumeShaderFormatFor(NativeApi api) noexcept
{
    return api == NativeApi::Vulkan ? plume::RenderShaderFormat::SPIRV : plume::RenderShaderFormat::DXIL;
}

inline constexpr const char* kNativePlumeHelperSpirvMissing = "helper spirv build";

// Each is the HLSL of the raw executor's helper of the same name, built at build time.
enum class NativePlumeHelperPass : std::uint8_t
{
    Copy,
    // Single-sample color through the gamma ramp (b0) to R10G10B10A2.
    Gamma,
    FrameResolve,
    GuestWordColor,
    // Depth in t0 and the stencil plane in t1.
    GuestWordDepth,
    SurfaceDepth,
};

constexpr bool NativePlumeHelperHasVariant(NativePlumeHelperPass pass, bool multisample)
{
    switch (pass)
    {
        case NativePlumeHelperPass::FrameResolve:
        case NativePlumeHelperPass::GuestWordColor:
        case NativePlumeHelperPass::GuestWordDepth:
            return true;
        default:
            return !multisample;
    }
}

constexpr std::uint32_t NativePlumeHelperTextureCount(NativePlumeHelperPass pass)
{
    return pass == NativePlumeHelperPass::GuestWordDepth ? 2 : 1;
}

constexpr bool NativePlumeHelperHasConstants(NativePlumeHelperPass pass)
{
    return pass != NativePlumeHelperPass::Copy;
}

constexpr plume::RenderFormat NativePlumeHelperFixedTarget(NativePlumeHelperPass pass)
{
    switch (pass)
    {
        case NativePlumeHelperPass::Gamma:
            return plume::RenderFormat::R10G10B10A2_UNORM;
        case NativePlumeHelperPass::GuestWordColor:
        case NativePlumeHelperPass::GuestWordDepth:
            return plume::RenderFormat::R32_UINT;
        case NativePlumeHelperPass::SurfaceDepth:
            return plume::RenderFormat::R32_FLOAT;
        default:
            return plume::RenderFormat::UNKNOWN;
    }
}

struct NativePlumeHelperTarget
{
    plume::RenderFormat format = plume::RenderFormat::UNKNOWN;
};

// A pipeline Plume wraps but D3D12 rejected is "helper pipeline creation" and is never cached.
struct NativePlumeHelperPipeline
{
    const plume::RenderPipeline* pipeline = nullptr;
    const char*                  refusal  = nullptr;
};

struct NativePlumeHelperBlob
{
    const void*   data  = nullptr;
    std::uint64_t size  = 0;
    const char*   entry = nullptr;
};

// The blob is empty for a format the build does not hold, or on a platform without the helpers.
NativePlumeHelperBlob NativePlumeHelperVertexBlob(plume::RenderShaderFormat format);
NativePlumeHelperBlob NativePlumeHelperPixelBlob(NativePlumeHelperPass pass, bool multisample, plume::RenderShaderFormat format);

// Not thread safe: the executor's stream thread owns it.
class NativePlumeHelpers
{
public:
    // A DXIL request needs a D3D12 device. A SPIR-V request on a non-D3D12 device needs the SPIR-V helper set
    // (REREVVED_NATIVE_HELPER_SPIRV), else it is refused as kNativePlumeHelperSpirvMissing; any other format
    // or backend is refused by name.
    static NativePlumeCreated<NativePlumeHelpers> Create(plume::RenderDevice& device, plume::RenderShaderFormat shaderFormat);

    const plume::RenderShader* Pixel(NativePlumeHelperPass pass, bool multisample) const;

    const plume::RenderPipelineLayout& Layout(NativePlumeHelperPass pass) const;

    // The format of target is ignored by passes with a fixed format. The pipeline lives as long as the helpers.
    NativePlumeHelperPipeline Pipeline(NativePlumeHelperPass pass, bool multisample, const NativePlumeHelperTarget& target);

private:
    explicit NativePlumeHelpers(plume::RenderDevice& device)
    : device_(device)
    {
    }

    static constexpr std::size_t kPasses = 6;

    using PipelineKey = std::tuple<std::uint8_t, bool, plume::RenderFormat>;

    plume::RenderDevice&                                          device_;
    std::unique_ptr<plume::RenderShader>                          vertex_;
    std::unique_ptr<plume::RenderShader>                          pixels_[kPasses][2];
    std::unique_ptr<plume::RenderPipelineLayout>                  layouts_[kPasses];
    std::map<PipelineKey, std::unique_ptr<plume::RenderPipeline>> pipelines_;
};

} // namespace rerevved::gpu
