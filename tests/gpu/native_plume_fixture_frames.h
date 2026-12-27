// Neutral frames the raw D3D12 fixture tests build, shared with the tests that
// run the same frames through the Plume executor. The builders are the fixtures'
// own; the raw tests include them instead of defining them.
#pragma once

#include "gpu/d3d12/native_render_frame.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace rerevved::tests::depth_only_frames
{

using namespace rerevved::gpu;

constexpr std::uint32_t kSize = 1024;
// Depths whose 24-bit codes neither round nor truncate differently.
constexpr float kOccluderDepth = 0.625F, kColorDepth = 0.75F;
// Color codes as UNORM bytes, R G B A.
constexpr std::array<std::uint8_t, 4> kClearCode{ 51, 102, 153, 204 }, kDrawCode{ 26, 200, 7, 255 };

// Positions as float4 at stride 16, two triangles per quad.
inline NativeDrawReplayRecipe quad(float left, float right, float depth)
{
    NativeDrawReplayRecipe draw;
    draw.schemaVersion    = 2;
    draw.width            = kSize;
    draw.height           = kSize;
    draw.sampleCount      = 1;
    draw.sampleMask       = 1;
    draw.vertexShaderHash = 1;
    draw.vertexShaderDxil.assign(4, 0);
    draw.vertexAttributeCount                           = 1;
    draw.vertexStrideBytes                              = 16;
    const std::array<std::array<float, 4>, 4> positions = { { { left, -1, depth, 1 }, { left, 1, depth, 1 }, { right, 1, depth, 1 }, { right, -1, depth, 1 } } };
    draw.vertexData.resize(sizeof(positions));
    std::memcpy(draw.vertexData.data(), positions.data(), sizeof(positions));
    draw.indices    = { 0, 1, 2, 0, 2, 3 };
    draw.indexCount = 6;
    draw.vertexConstants.resize(4096);
    draw.pixelConstants.resize(3584);
    draw.sharedConstants.resize(336);
    draw.viewport = { 0, 0, float(kSize), float(kSize), 0, 1 };
    draw.scissor  = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
    return draw;
}

// The left half at kOccluderDepth, z:always with depth write and no color.
inline NativeDrawReplayRecipe occluder()
{
    auto draw               = quad(-1, 0, kOccluderDepth);
    draw.depthOnly          = true;
    draw.blend.writeMask    = 0;
    draw.depth.enabled      = true;
    draw.depth.writeEnabled = true;
    draw.depth.compare      = 8;
    return draw;
}

// The whole target at kColorDepth under a less-than test.
inline NativeDrawReplayRecipe colorDraw()
{
    auto draw            = quad(-1, 1, kColorDepth);
    draw.pixelShaderHash = 2;
    draw.pixelShaderDxil.assign(4, 0);
    draw.depth.enabled      = true;
    draw.depth.writeEnabled = true;
    draw.depth.compare      = 2;
    return draw;
}

inline NativeRenderFrame frameOf(std::vector<NativeDrawReplayRecipe> draws)
{
    NativeRenderFrame frame;
    frame.textures.push_back({ 1, kSize, kSize, NativeDrawReplayTextureFormat::Rgba8, 1 });
    NativeRenderFramePass pass;
    // RT0 k_8_8_8_8 at EDRAM 0 over depth at 0x4C0, as pass 0 binds them.
    pass.target = { kSize, kSize, 1, NativeDrawReplayTargetFormat::Rgba8, 0, 0x4C0 };
    NativeRenderFramePass::Clear clear;
    clear.rectangle = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
    clear.color = clear.depth = clear.stencil = true;
    for (int c = 0; c < 4; ++c)
        clear.colorValue[c] = kClearCode[c] / 255.0F;
    clear.depthValue = 1.0F;
    pass.clears.push_back(clear);
    pass.draws = std::move(draws);
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width = resolve.height = kSize;
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    frame.outputTextureId = 1;
    frame.retainOnly = frame.returnRawOutput = true;
    return frame;
}

} // namespace rerevved::tests::depth_only_frames

namespace rerevved::tests::mrt_frames
{

using namespace rerevved::gpu;

constexpr std::uint32_t kWidth = 1280, kHeight = 720;

inline NativeRenderFramePass::Target mrtTarget(std::uint32_t width = kWidth, std::uint32_t height = kHeight)
{
    // The post-ESRB pass: RT0 k_8_8_8_8 at EDRAM 0, RT1 k_2_10_10_10 at 0x21C, depth at 0x5E4.
    NativeRenderFramePass::Target target{ width, height, 4, NativeDrawReplayTargetFormat::Rgba8, 0, 0x5E4 };
    target.extraColorTargets  = 1;
    target.extraFormats[0]    = NativeDrawReplayTargetFormat::Rgb10a2;
    target.extraEdramBases[0] = 0x21C;
    return target;
}

// Validation needs only well-formed byte sizes; the D3D12 mode compiles real shaders.
inline NativeDrawReplayRecipe mrtDraw(std::uint32_t width = kWidth, std::uint32_t height = kHeight)
{
    NativeDrawReplayRecipe draw;
    draw.schemaVersion    = 2;
    draw.width            = width;
    draw.height           = height;
    draw.sampleCount      = 4;
    draw.sampleMask       = 9;
    draw.vertexShaderHash = 1;
    draw.pixelShaderHash  = 2;
    draw.vertexShaderDxil.assign(4, 0);
    draw.pixelShaderDxil.assign(4, 0);
    draw.vertexAttributeCount                           = 1;
    draw.vertexStrideBytes                              = 16;
    const std::array<std::array<float, 4>, 3> positions = { { { -1, -1, 0, 1 }, { -1, 3, 0, 1 }, { 3, -1, 0, 1 } } };
    draw.vertexData.resize(sizeof(positions));
    std::memcpy(draw.vertexData.data(), positions.data(), sizeof(positions));
    draw.indices    = { 0, 1, 2 };
    draw.indexCount = 3;
    draw.vertexConstants.resize(4096);
    draw.pixelConstants.resize(3584);
    draw.sharedConstants.resize(336);
    draw.viewport               = { 0, 0, float(width), float(height), 0, 1 };
    draw.scissor                = { 0, 0, std::int32_t(width), std::int32_t(height) };
    draw.extraTargetCount       = 1;
    draw.extraTargets[0].format = NativeDrawReplayTargetFormat::Rgb10a2;
    return draw;
}

inline NativeRenderFramePass::Clear colorClear(NativeDrawReplayScissor rect, std::uint8_t targets, std::array<float, 4> value)
{
    NativeRenderFramePass::Clear clear;
    clear.rectangle    = rect;
    clear.color        = true;
    clear.colorTargets = targets;
    clear.colorValue   = value;
    return clear;
}

inline NativeRenderFrameResolve guestResolve(std::uint64_t texture, bool depth, std::uint32_t colorTarget, NativeGuestWordPacking packing, std::array<std::uint32_t, 2> samples, std::uint32_t width = kWidth, std::uint32_t height = kHeight)
{
    NativeRenderFrameResolve resolve;
    resolve.textureId   = texture;
    resolve.depth       = depth;
    resolve.colorTarget = colorTarget;
    resolve.width       = width;
    resolve.height      = height;
    resolve.samples     = samples;
    resolve.guestWords  = packing;
    return resolve;
}

} // namespace rerevved::tests::mrt_frames

// Frames shaped like the raw fixtures' (the MRT resolve checks and the frame
// assembler's raw-resolve and alias checks), for tests that run them through
// both executors. A separate namespace keeps the names clear of the raw tests,
// which use the namespaces above directly.
namespace rerevved::tests::plume_frames
{

using namespace rerevved::gpu;

constexpr std::uint32_t kW = 64, kH = 16;

struct Rect
{
    std::uint32_t left, top, right, bottom;

    NativeDrawReplayScissor Scissor() const
    {
        return { std::int32_t(left), std::int32_t(top), std::int32_t(right), std::int32_t(bottom) };
    }
};

constexpr Rect kRectA{ 4, 2, 40, 12 }, kRectB{ 20, 0, 64, 9 }, kRectC{ 0, 6, 30, 16 };

// The MRT fixture's clears at kW by kH over its post-ESRB target: RT0 in A, RT1
// in B, depth and stencil in C. Four samples.
inline NativeRenderFramePass msaaClearedPass()
{
    NativeRenderFramePass pass;
    pass.target = mrt_frames::mrtTarget(kW, kH);
    pass.clears.push_back(mrt_frames::colorClear(kRectA.Scissor(), 1, { 0.2F, 0.4F, 0.6F, 0.8F }));
    pass.clears.push_back(mrt_frames::colorClear(kRectB.Scissor(), 2, { 1.0F, 0.75F, 0.25F, 0.333F }));
    NativeRenderFramePass::Clear depth;
    depth.rectangle = kRectC.Scissor();
    depth.depth = depth.stencil = true;
    depth.depthValue            = 0.75F;
    depth.stencilValue          = 0x5A;
    pass.clears.push_back(depth);
    return pass;
}

// A frame of one pass resolving one declared kW by kH texture, with the output the
// raw executor needs and the key that retains it.
inline NativeRenderFrame resolveFrame(NativeRenderFramePass pass, const NativeRenderFrameResolve& resolve, NativeDrawReplayTextureFormat format, std::uint64_t key)
{
    NativeRenderFrame frame;
    frame.textures.push_back({ resolve.textureId, kW, kH, format, key });
    pass.resolves = { resolve };
    frame.passes.push_back(std::move(pass));
    frame.outputTextureId = resolve.textureId;
    frame.retainOnly = frame.returnRawOutput = true;
    return frame;
}

// The assembler fixture's raw clear: a background, then three patches, over a
// square target of the form's color format, resolved whole to one texture.
inline NativeRenderFrame assemblerClearFrame(std::uint32_t size, NativeGuestWordPacking words, NativeDrawReplayTargetFormat target, std::uint64_t key)
{
    const std::array<std::pair<NativeDrawReplayScissor, std::array<float, 4>>, 4> patches{ {
        { { 0, 0, std::int32_t(size), std::int32_t(size) }, { 1.0F, 0.2F, 0.6F, 0.0F } },
        { { 40, 8, 72, 24 }, { 0.0F, 0.4F, 0.8F, 1.0F } },
        { { 512, 300, 1000, 333 }, { 0.8F, 1.0F, 0.2F, 0.4F } },
        { { 3, 900, 17, 1024 }, { 0.6F, 0.0F, 1.0F, 0.8F } },
    } };
    NativeRenderFrame                                                             frame;
    frame.textures.push_back({ 1, size, size, words != NativeGuestWordPacking::None ? NativeDrawReplayTextureFormat::R32Uint : NativeDrawReplayTextureFormat::Rgba8, key });
    NativeRenderFramePass pass;
    pass.target = { size, size, 1, target };
    for (const auto& [rectangle, value] : patches)
    {
        NativeRenderFramePass::Clear clear;
        clear.rectangle  = rectangle;
        clear.color      = true;
        clear.colorValue = value;
        pass.clears.push_back(clear);
    }
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width = resolve.height = size;
    resolve.guestWords             = words;
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    frame.outputTextureId = 1;
    frame.retainOnly = frame.returnRawOutput = true;
    return frame;
}

} // namespace rerevved::tests::plume_frames
