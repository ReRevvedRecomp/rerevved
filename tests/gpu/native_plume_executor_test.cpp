// The Plume frame executor: the frames it refuses before recording, and on a
// real Plume D3D12 device clear passes and guest draws that are recorded,
// submitted, completed and retired in order, with the pixels read back and
// compared against what each draw must produce, plus the discard, batch split
// and back-pressure paths.

#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/plume/native_pipeline_precache.h"
#include "gpu/plume/native_plume_copy_recorder.h"
#include "gpu/plume/native_plume_executor.h"

#include "native_plume_debug_layer.h"
#include "native_plume_fixture_frames.h"

#include <rex/cvar.h>

#include <Windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

REXCVAR_DECLARE(bool, native_vertex_residency);
REXCVAR_DECLARE(bool, native_vertex_residency_exact);

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace plume;

constexpr std::uint32_t kSize = 64;

NativeRenderFramePass::Clear Rect(std::int32_t left, std::int32_t right, std::array<float, 4> value, std::uint8_t mask = 1)
{
    NativeRenderFramePass::Clear clear;
    clear.rectangle    = { left, 0, right, std::int32_t(kSize) };
    clear.color        = true;
    clear.colorTargets = mask;
    clear.colorValue   = value;
    return clear;
}

NativeRenderFramePass ClearPass(std::vector<NativeRenderFramePass::Clear> clears, bool preserve = false)
{
    NativeRenderFramePass pass;
    pass.target                      = { kSize, kSize, 1, NativeDrawReplayTargetFormat::Rgba8 };
    pass.preservePreviousAttachments = preserve;
    pass.clears                      = std::move(clears);
    return pass;
}

NativeRenderFrame FrameOf(std::vector<NativeRenderFramePass> passes)
{
    NativeRenderFrame frame;
    frame.passes = std::move(passes);
    return frame;
}

NativeTextureDesc TargetDesc(NativeTextureFormat format = NativeTextureFormat::Rgba8)
{
    NativeTextureDesc desc;
    desc.width      = kSize;
    desc.height     = kSize;
    desc.format     = format;
    desc.usage      = kNativeTextureColorTarget;
    desc.initialUse = NativeTextureInitialUse::ColorTarget;
    return desc;
}

constexpr std::uint32_t kMagenta = 0xFFFF00FF; // Rgba8 bytes 255, 0, 255, 255
constexpr std::uint32_t kRed     = 0xFF0000FF; // Rgba8 bytes 255, 0, 0, 255

struct Rig
{
    std::unique_ptr<RenderInterface>     iface;
    std::unique_ptr<RenderDevice>        device;
    std::unique_ptr<NativePlumeExecutor> executor;
    std::unique_ptr<RenderBuffer>        readback;
    std::uint64_t                        readbackBytes = 0;

    bool Open(const NativePlumeExecutorOptions& options = {})
    {
        if (!rerevved::tests::plume_probe::D3D12Present())
            return false;
        iface = CreateD3D12Interface();
        REQUIRE(iface);
        device = iface->createDevice();
        REQUIRE(device);
        rerevved::tests::plume_debug::Attach(*device);
        auto created = NativePlumeExecutor::Create(*device, options);
        REQUIRE(created.object);
        executor      = std::move(created.object);
        readbackBytes = std::uint64_t(kSize) * kSize * 4;
        readback      = device->createBuffer(RenderBufferDesc::ReadbackBuffer(readbackBytes));
        REQUIRE(readback);
        return true;
    }

    // The pixel words of count pooled target textures of desc, which the last
    // completed frame left there. Takes them all before giving any back, so
    // they are different textures, copies each out on the executor's queue and
    // returns them.
    std::vector<std::vector<std::uint32_t>> ReadMany(const NativeTextureDesc& desc, std::size_t count)
    {
        REQUIRE(executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
        if (readbackBytes < std::uint64_t(desc.width) * desc.height * 4)
        {
            readbackBytes = std::uint64_t(desc.width) * desc.height * 4;
            readback      = device->createBuffer(RenderBufferDesc::ReadbackBuffer(readbackBytes));
            REQUIRE(readback);
        }
        auto&                                   resources = executor->Resources();
        std::vector<NativePlumeTexturePtr>      held;
        std::vector<std::vector<std::uint32_t>> all;
        for (std::size_t index = 0; index < count; ++index)
        {
            auto taken = resources.TakeTexture(desc, executor->PlumeTimeline().Completed());
            REQUIRE(taken.texture);
            UNSCOPED_INFO("the texture must come from the pool, where the frame returned it");
            REQUIRE(!taken.fresh);
            held.push_back(std::move(taken.texture));
        }
        for (auto& texture : held)
        {
            auto list = executor->Queue().createCommandList();
            REQUIRE(list);
            NativePlumeCopyRecorder copies(*list);
            list->begin();
            copies.TransitionTexture({ texture.get() }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
            copies.CopyTextureToBuffer({ { texture.get() }, { readback.get() }, { 0, desc.width, desc.height, 1, desc.width * 4, desc.format }, 0, 0, 0 });
            copies.TransitionTexture({ texture.get() }, NativeTextureUse::CopySource, NativeTextureUse::ColorTarget);
            list->end();
            auto fence = device->createCommandFence();
            REQUIRE(fence);
            const RenderCommandList* raw = list.get();
            REQUIRE(executor->Queue().executeCommandListsChecked(&raw, 1, nullptr, 0, nullptr, 0, fence.get()).status == RenderSubmitStatus::SUBMITTED);
            REQUIRE(executor->Queue().waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);
            std::vector<std::uint32_t> words(std::size_t(desc.width) * desc.height);
            const auto*                bytes = static_cast<const std::uint8_t*>(readback->map());
            REQUIRE(bytes);
            std::memcpy(words.data(), bytes, words.size() * 4);
            readback->unmap();
            all.push_back(std::move(words));
        }
        for (auto& texture : held)
            REQUIRE(resources.ReturnTexture(desc, texture, 0));
        return all;
    }

    // Destroys the pooled textures of desc, so that what the next frame returns is all
    // the pool holds of it.
    void Forget(const NativeTextureDesc& desc)
    {
        REQUIRE(executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
        auto&                              resources = executor->Resources();
        std::vector<NativePlumeTexturePtr> held;
        for (;;)
        {
            auto taken = resources.TakeTexture(desc, executor->PlumeTimeline().Completed());
            REQUIRE(taken.texture);
            if (taken.fresh)
                break;
            held.push_back(std::move(taken.texture));
        }
    }

    // Whether a full-screen draw at depth z and stencil reference ref passes an
    // equality depth and stencil test against the depth texture the last frame
    // left in the pool: the only way to read a depth-stencil texture back here.
    bool DepthStencilEquals(float z, std::uint32_t ref)
    {
        REQUIRE(executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
        NativeTextureDesc depthDesc;
        depthDesc.width  = kSize;
        depthDesc.height = kSize;
        depthDesc.format = NativeTextureFormat::Depth24Stencil8;
        depthDesc.usage  = kNativeTextureDepthTarget;
        auto& resources  = executor->Resources();
        auto  depth      = resources.TakeTexture(depthDesc, executor->PlumeTimeline().Completed());
        REQUIRE(depth.texture);
        REQUIRE(!depth.fresh);

        const auto compile = [](const std::string& source, const char* target)
        {
            Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
            const auto                       hr = D3DCompile(source.c_str(), source.size(), "probe", nullptr, nullptr, "main", target, 0, 0, &code, &errors);
            INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
            REQUIRE(SUCCEEDED(hr));
            return std::vector<std::uint8_t>(static_cast<const std::uint8_t*>(code->GetBufferPointer()), static_cast<const std::uint8_t*>(code->GetBufferPointer()) + code->GetBufferSize());
        };
        const auto vertexBytes = compile(std::format("float4 main(uint id : SV_VertexID) : SV_Position {{ float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, {:.8f}, 1.0); }}", z), "vs_5_1");
        const auto pixelBytes  = compile("float4 main() : SV_Target { return float4(0, 1, 0, 1); }", "ps_5_1");
        const auto vertex      = device->createShader(vertexBytes.data(), vertexBytes.size(), "main", RenderShaderFormat::DXIL);
        const auto pixel       = device->createShader(pixelBytes.data(), pixelBytes.size(), "main", RenderShaderFormat::DXIL);
        REQUIRE((vertex && pixel));
        auto                       layout = device->createPipelineLayout(RenderPipelineLayoutDesc());
        RenderGraphicsPipelineDesc desc;
        desc.pipelineLayout                   = layout.get();
        desc.vertexShader                     = vertex.get();
        desc.pixelShader                      = pixel.get();
        desc.depthClipEnabled                 = true;
        desc.depthEnabled                     = true;
        desc.depthWriteEnabled                = false;
        desc.depthFunction                    = RenderComparisonFunction::EQUAL;
        desc.stencilEnabled                   = true;
        desc.stencilReadMask                  = 0xFF;
        desc.stencilWriteMask                 = 0;
        desc.dynamicStencilReferenceEnabled   = true;
        desc.stencilFrontFace.compareFunction = RenderComparisonFunction::EQUAL;
        desc.stencilBackFace.compareFunction  = RenderComparisonFunction::EQUAL;
        desc.renderTargetCount                = 1;
        desc.renderTargetFormat[0]            = RenderFormat::R8G8B8A8_UNORM;
        desc.renderTargetBlend[0]             = RenderBlendDesc::Copy();
        desc.depthTargetFormat                = RenderFormat::D24_UNORM_S8_UINT;
        auto pipeline                         = device->createGraphicsPipeline(desc);
        REQUIRE(pipeline);
        NativeTextureDesc colorDesc = TargetDesc();
        colorDesc.usage             = kNativeTextureColorTarget | kNativeTextureCopySource;
        auto color                  = CreateNativePlumeTexture(*device, colorDesc);
        REQUIRE(color.object);
        const RenderTexture* attachments[1] = { color.object.get() };
        auto                 framebuffer    = device->createFramebuffer(RenderFramebufferDesc(attachments, 1, depth.texture.get()));
        REQUIRE(framebuffer);

        auto list = executor->Queue().createCommandList();
        REQUIRE(list);
        NativePlumeCopyRecorder copies(*list);
        list->begin();
        list->barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(color.object.get(), RenderTextureLayout::COLOR_WRITE));
        list->barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(depth.texture.get(), RenderTextureLayout::DEPTH_WRITE));
        list->setFramebuffer(framebuffer.get());
        list->clearColor(0, RenderColor(0, 0, 0, 0));
        list->setGraphicsPipelineLayout(layout.get());
        list->setPipeline(pipeline.get());
        list->setViewports(RenderViewport(0.0F, 0.0F, float(kSize), float(kSize)));
        list->setScissors(RenderRect(0, 0, std::int32_t(kSize), std::int32_t(kSize)));
        list->setStencilReference(ref);
        list->drawInstanced(3, 1, 0, 0);
        copies.TransitionTexture({ color.object.get() }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
        copies.CopyTextureToBuffer({ { color.object.get() }, { readback.get() }, { 0, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
        list->end();
        auto fence = device->createCommandFence();
        REQUIRE(fence);
        const RenderCommandList* raw = list.get();
        REQUIRE(executor->Queue().executeCommandListsChecked(&raw, 1, nullptr, 0, nullptr, 0, fence.get()).status == RenderSubmitStatus::SUBMITTED);
        REQUIRE(executor->Queue().waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);
        const auto* bytes = static_cast<const std::uint8_t*>(readback->map());
        REQUIRE(bytes);
        std::uint32_t word = 0;
        std::memcpy(&word, bytes + (std::size_t(kSize / 2) * kSize + kSize / 2) * 4, 4);
        readback->unmap();
        REQUIRE(resources.ReturnTexture(depthDesc, depth.texture, 0));
        return word == 0xFF00FF00;
    }
};

std::uint32_t At(const std::vector<std::uint32_t>& words, std::uint32_t x, std::uint32_t y)
{
    return words[std::size_t(y) * kSize + x];
}

std::size_t CountAt(const std::vector<std::vector<std::uint32_t>>& all, std::uint32_t x, std::uint32_t y, std::uint32_t value)
{
    return std::size_t(std::count_if(all.begin(), all.end(), [&](const auto& words)
                                     {
                                         return At(words, x, y) == value;
                                     }));
}

std::size_t Barriers(const NativePlumeCallCounts& counts)
{
    return counts[static_cast<std::size_t>(NativePlumeCall::Barriers)];
}

std::vector<std::uint8_t> Compile(const std::string& source, const char* target)
{
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const auto                       hr = D3DCompile(source.c_str(), source.size(), "draw", nullptr, nullptr, "main", target, 0, 0, &code, &errors);
    INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
    REQUIRE(SUCCEEDED(hr));
    const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
    return { bytes, bytes + code->GetBufferSize() };
}

// Two float4 attributes per vertex: the position, and a texture coordinate in
// xy. The vertex constants are an offset added to the position.
const std::vector<std::uint8_t>& VertexShader()
{
    static const auto bytes = Compile("cbuffer Vertex : register(b0, space4) { float4 offset; };\n"
                                      "struct Out { float4 position : SV_Position; float2 uv : TEXCOORD0; };\n"
                                      "Out main(float4 position : TEXCOORD0, float4 uv : TEXCOORD1) { Out o; o.position = position + float4(offset.xy, 0, 0); o.uv = uv.xy; return o; }",
                                      "vs_5_1");
    return bytes;
}

// The pixel constants are the color.
const std::vector<std::uint8_t>& FlatShader()
{
    static const auto bytes = Compile("cbuffer Pixel : register(b1, space4) { float4 color; };\n"
                                      "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return color; }",
                                      "ps_5_1");
    return bytes;
}

// Point samples slot 0 at the vertex coordinate.
const std::vector<std::uint8_t>& SampleShader()
{
    static const auto bytes = Compile("Texture2D<float4> t : register(t0, space0);\n"
                                      "SamplerState s : register(s0, space3);\n"
                                      "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return t.SampleLevel(s, uv, 0); }",
                                      "ps_5_1");
    return bytes;
}

// Reads texel (0, 0) of the mip level in the pixel constants.
const std::vector<std::uint8_t>& LoadShader()
{
    static const auto bytes = Compile("Texture2D<float4> t : register(t0, space0);\n"
                                      "cbuffer Pixel : register(b1, space4) { float4 params; };\n"
                                      "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return t.Load(int3(0, 0, int(params.x))); }",
                                      "ps_5_1");
    return bytes;
}

// Samples the cube slot 0 along the direction in the pixel constants.
const std::vector<std::uint8_t>& CubeShader()
{
    static const auto bytes = Compile("TextureCube<float4> c : register(t0, space2);\n"
                                      "SamplerState s : register(s0, space3);\n"
                                      "cbuffer Pixel : register(b1, space4) { float4 direction; };\n"
                                      "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return c.SampleLevel(s, direction.xyz, 0); }",
                                      "ps_5_1");
    return bytes;
}

std::uint32_t Word(std::uint32_t r, std::uint32_t g, std::uint32_t b, std::uint32_t a)
{
    return r | g << 8 | b << 16 | a << 24;
}

// Writes four floats at the start of a constant block.
void SetFloats(std::vector<std::uint8_t>& bytes, float a, float b, float c, float d)
{
    const float values[4] = { a, b, c, d };
    if (bytes.size() < sizeof(values))
        bytes.resize(sizeof(values));
    std::memcpy(bytes.data(), values, sizeof(values));
}

struct Area
{
    float left = -1, right = 1, bottom = -1, top = 1, depth = 0.5F;
};

// A quad of two triangles over area, drawn with the flat shader in the color
// of its pixel constants, with every slot but RT0 masked.
NativeDrawReplayRecipe Quad(const Area& area, float r, float g, float b, float a = 1.0F)
{
    NativeDrawReplayRecipe draw;
    draw.schemaVersion         = 2;
    draw.width                 = kSize;
    draw.height                = kSize;
    draw.sampleCount           = 1;
    draw.sampleMask            = 1;
    draw.vertexShaderHash      = 1;
    draw.pixelShaderHash       = 2;
    draw.vertexShaderDxil      = VertexShader();
    draw.pixelShaderDxil       = FlatShader();
    draw.vertexAttributeCount  = 2;
    draw.vertexStrideBytes     = 32;
    draw.maskUnboundTargets    = true;
    const float vertices[4][8] = { { area.left, area.bottom, area.depth, 1, 0, 1, 0, 0 },
                                   { area.left, area.top, area.depth, 1, 0, 0, 0, 0 },
                                   { area.right, area.top, area.depth, 1, 1, 0, 0, 0 },
                                   { area.right, area.bottom, area.depth, 1, 1, 1, 0, 0 } };
    draw.vertexData.resize(sizeof(vertices));
    std::memcpy(draw.vertexData.data(), vertices, sizeof(vertices));
    draw.indices    = { 0, 1, 2, 0, 2, 3 };
    draw.indexCount = 6;
    // The sizes frame validation requires of the three constant blocks.
    draw.vertexConstants.resize(4096);
    draw.pixelConstants.resize(3584);
    draw.sharedConstants.resize(336);
    SetFloats(draw.vertexConstants, 0, 0, 0, 0);
    SetFloats(draw.pixelConstants, r, g, b, a);
    draw.viewport = { 0, 0, float(kSize), float(kSize), 0, 1 };
    draw.scissor  = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
    return draw;
}

void SetTexture(NativeDrawReplayRecipe& draw, const std::shared_ptr<const std::vector<std::uint8_t>>& bytes, std::uint32_t size, std::uint32_t mips, NativeDrawReplayTextureDimension dimension, std::array<std::uint8_t, 4> swizzle = { 0, 1, 2, 3 })
{
    auto& texture       = draw.textures[0];
    texture.sharedBytes = bytes;
    texture.width       = size;
    texture.height      = size;
    texture.format      = NativeDrawReplayTextureFormat::Rgba8;
    texture.mipLevels   = mips;
    texture.dimension   = dimension;
    texture.swizzle     = swizzle;
    draw.textureMask    = 1;
}

// The frame as the stream would validate it: the executor's frame plus the
// resolve and output a validated frame must name, which the executor refuses.
void RequireValid(NativeRenderFrame frame)
{
    frame.textures.push_back({ 1, kSize, kSize, NativeDrawReplayTextureFormat::Rgba8, 1 });
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width     = kSize;
    resolve.height    = kSize;
    // A pass of its own, so that a pass of 4096 draws stays within the command bound.
    NativeRenderFramePass last;
    last.target                      = GetNativeRenderFrameTarget(frame.passes.back());
    last.preservePreviousAttachments = true;
    last.resolves.push_back(resolve);
    frame.passes.push_back(std::move(last));
    frame.outputTextureId = 1;
    frame.retainOnly = frame.returnRawOutput = true;
    std::string error;
    const bool  valid = ValidateNativeRenderFrame(frame, error);
    INFO("frame validation: " + error);
    REQUIRE(valid);
}

// A frame the real validator admits, in the form the executor takes.
NativeRenderFrame Checked(std::vector<NativeRenderFramePass> passes)
{
    auto frame = FrameOf(std::move(passes));
    RequireValid(frame);
    return frame;
}

NativeRenderFramePass DrawPass(std::vector<NativeDrawReplayRecipe> draws, bool preserve = false)
{
    NativeRenderFramePass pass;
    pass.preservePreviousAttachments = preserve;
    pass.draws                       = std::move(draws);
    return pass;
}

std::shared_ptr<const std::vector<std::uint8_t>> Solid(std::size_t texels, std::uint8_t r, std::uint8_t g, std::uint8_t b)
{
    std::vector<std::uint8_t> bytes;
    for (std::size_t texel = 0; texel < texels; ++texel)
        bytes.insert(bytes.end(), { r, g, b, 255 });
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
}

} // namespace

TEST_CASE("native_plume_executor_refusals", "[ctest][native-plume-executor]")
{
    UNSCOPED_INFO("a frame of clear passes is recordable");
    CHECK(NativePlumeFrameRefusal(NativeRenderFrame{}) == nullptr);
    CHECK(NativePlumeFrameRefusal(FrameOf({ ClearPass({ Rect(0, kSize, { 0, 0, 0, 0 }) }) })) == nullptr);

    const auto refusal = [](const NativeRenderFrame& frame)
    {
        const char* name = NativePlumeFrameRefusal(frame);
        return std::string(name ? name : "");
    };
    NativeRenderFrame frame = FrameOf({ ClearPass({}) });

    auto drawn = frame;
    drawn.passes[0].draws.emplace_back();
    UNSCOPED_INFO("a draw of CPU textures is recordable");
    CHECK(refusal(drawn) == "");

    auto sampled                                 = drawn;
    sampled.passes[0].draws[0].textureMask       = 1;
    sampled.passes[0].draws[0].textures[0].width = 4;
    CHECK(refusal(sampled) == "");
    UNSCOPED_INFO("a draw that samples a frame texture is recordable; whether a resolve or import made it is decided when it is recorded");
    auto framed                                          = sampled;
    framed.passes[0].draws[0].textures[0].frameTextureId = 7;
    CHECK(refusal(framed) == "");
    UNSCOPED_INFO("a one-dimensional texture and initial samples are named");
    auto line                                     = sampled;
    line.passes[0].draws[0].textures[0].dimension = NativeDrawReplayTextureDimension::Texture1D;
    CHECK(refusal(line) == "one-dimensional textures");
    auto first                              = drawn;
    first.passes[0].draws[0].initialSample0 = { 1 };
    CHECK(refusal(first) == "initial samples");
    auto depthSamples                                    = drawn;
    depthSamples.passes[0].draws[0].depth.initialSamples = { 1 };
    CHECK(refusal(depthSamples) == "initial samples");

    UNSCOPED_INFO("resolves into declared textures are recordable, a readback of one included; whether the frame may return it is decided when it runs");
    auto resolved = frame;
    resolved.passes[0].resolves.emplace_back();
    CHECK(refusal(resolved) == "");
    resolved.passes[0].resolves[0].readback = true;
    CHECK(refusal(resolved) == "");

    UNSCOPED_INFO("a declared texture, one retained for a later import and an import are recordable");
    auto declared = frame;
    declared.textures.push_back({ 1, kSize, kSize, NativeDrawReplayTextureFormat::Rgba8 });
    CHECK(refusal(declared) == "");
    auto retained = frame;
    retained.textures.push_back({ 1, kSize, kSize, NativeDrawReplayTextureFormat::Rgba8, 1 });
    CHECK(refusal(retained) == "");
    auto imported = frame;
    imported.textures.push_back({ 1, kSize, kSize, NativeDrawReplayTextureFormat::Rgba8, 1, true });
    CHECK(refusal(imported) == "");

    auto sourced                      = frame;
    sourced.passes[0].colorSourcePass = 1;
    CHECK(refusal(sourced) == "");

    auto resumed                        = frame;
    resumed.passes[0].resumeAttachments = true;
    CHECK(refusal(resumed) == "");

    auto output            = frame;
    output.outputTextureId = 1;
    CHECK(refusal(output) == "a frame output without a GPU destination");
    const std::pair<bool NativeRenderFrame::*, const char*> flags[] = {
        { &NativeRenderFrame::returnResolvedOutput, "a resolved output readback without a GPU output" },
        { &NativeRenderFrame::returnGpuOutput, "a GPU output without a declared texture" },
        { &NativeRenderFrame::returnRawOutput, "a raw output readback without a retained frame" },
    };
    for (const auto& [member, text] : flags)
    {
        auto flagged    = frame;
        flagged.*member = true;
        CHECK(refusal(flagged) == text);
    }
    auto path       = frame;
    path.outputPath = "capture.bin";
    CHECK(refusal(path) == "a frame output file");
    auto sized            = frame;
    sized.returnGpuOutput = true;
    sized.outputTextureId = 1;
    sized.textures.push_back({ 1, kSize, kSize, NativeDrawReplayTextureFormat::Rgba8, 1 });
    CHECK(refusal(sized) == "a GPU output that is not a 1280x720 Rgba8 texture");

    UNSCOPED_INFO("resolve surfaces and released keys are recordable");
    auto surfaced = frame;
    surfaced.surfaces.emplace_back();
    CHECK(refusal(surfaced) == "");
    auto released = frame;
    released.releasedSurfaces.push_back(1);
    CHECK(refusal(released) == "");

    UNSCOPED_INFO("one resolved texture adopted under two keys is named; the same key twice and an imported texture are not");
    auto shared = frame;
    shared.textures.push_back({ 77, 4, 4, NativeDrawReplayTextureFormat::Rgba8 });
    shared.surfaces.push_back({ 77, 10, 0, 0, 0, 0, 0 });
    shared.surfaces.push_back({ 77, 10, 0, 0, 0, 0, 0 });
    CHECK(refusal(shared) == "");
    shared.surfaces.push_back({ 77, 11, 0, 0, 0, 0, 0 });
    CHECK(refusal(shared) == "one texture under two surface keys");
    shared.textures.back().imported = true;
    CHECK(refusal(shared) == "");

    UNSCOPED_INFO("a retained frame without an output, and a present extent the raw executor never reads, are recordable; a retained frame that also presents is named");
    auto retainOnly       = frame;
    retainOnly.retainOnly = true;
    CHECK(refusal(retainOnly) == "");
    retainOnly.returnGpuOutput = true;
    CHECK(refusal(retainOnly) == "a retained frame with a GPU output");
    auto extent                = frame;
    extent.presentExtent.width = 1280;
    CHECK(refusal(extent) == "");
    UNSCOPED_INFO("a tail names the output texture its prefix declared, which is checked when it runs");
    auto tail                  = frame;
    tail.continuedPrefixPasses = 1;
    tail.returnGpuOutput       = true;
    tail.outputTextureId       = 1;
    CHECK(refusal(tail) == "");
}

TEST_CASE("native_plume_executor_clears_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    std::vector<NativePlumeFrameOutcome> seen;
    Rig                                  rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");

    const auto collect = [&](const NativePlumeFrameOutcome& outcome)
    {
        seen.push_back(outcome);
    };

    // A pass owns four host color slots, as in the raw executor, all of one
    // shape; a slot is told apart by what was cleared into it.
    const auto slots = [&](const NativeTextureDesc& desc = TargetDesc())
    {
        return rig.ReadMany(desc, 4);
    };

    UNSCOPED_INFO("a frame that clears the left half of slot 0 shows it there, over a zero fill of every slot");
    const auto first = rig.executor->Execute(FrameOf({ ClearPass({ Rect(0, kSize / 2, { 1, 0, 1, 1 }) }) }), collect);
    REQUIRE(first.submitted);
    CHECK(first.value == 1);
    CHECK(seen.empty());
    auto all = slots();
    REQUIRE(seen.size() == 1);
    CHECK((seen[0].success && seen[0].value == 1 && seen[0].error.empty()));
    CHECK(CountAt(all, 8, 32, kMagenta) == 1);
    CHECK(CountAt(all, 8, 32, 0) == 3);
    CHECK(CountAt(all, 56, 32, 0) == 4);

    UNSCOPED_INFO("the next frame's targets are the pooled textures of the first, and a preserving pass keeps what the pass before it left");
    const auto poolHits = [&]
    {
        // The targets are attachments, which have a pool of their own.
        return rig.executor->Resources().TexturePool().Stats().hits + rig.executor->Resources().AttachmentPool().Stats().hits;
    };
    const auto hitsBefore = poolHits();
    const auto second     = rig.executor->Execute(FrameOf({ ClearPass({ Rect(0, kSize, { 1, 0, 0, 1 }) }), ClearPass({ Rect(0, kSize / 2, { 1, 0, 1, 1 }) }, true) }), collect);
    REQUIRE(second.submitted);
    CHECK(second.value == 2);
    CHECK(poolHits() == hitsBefore + 4);
    all = slots();
    REQUIRE(seen.size() == 2);
    CHECK(seen[1].value == 2);
    CHECK(CountAt(all, 8, 32, kMagenta) == 1);
    CHECK(CountAt(all, 56, 32, kRed) == 1);
    CHECK(CountAt(all, 8, 32, 0) == 3);

    UNSCOPED_INFO("a pass that is not preserved starts every slot at zero again");
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({}) }), collect).submitted);
    all = slots();
    CHECK(CountAt(all, 8, 32, 0) == 4);
    CHECK(CountAt(all, 56, 32, 0) == 4);

    UNSCOPED_INFO("the clear mask is a slot bitmask over the four host slots, as in the raw executor: slot 1 clears with no extra target, a bit past slot 3 clears nothing");
    for (const auto& [mask, cleared] : std::vector<std::pair<std::uint8_t, std::size_t>>{ { 0b0010, 1 }, { 0b0101, 2 }, { 0b1111, 4 }, { 0b10000, 0 } })
    {
        REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({ Rect(0, kSize, { 1, 0, 1, 1 }, mask) }) }), collect).submitted);
        all = slots();
        UNSCOPED_INFO(std::format("mask {:#07b}", mask));
        CHECK(CountAt(all, 32, 32, kMagenta) == cleared);
        CHECK(CountAt(all, 32, 32, 0) == 4 - cleared);
    }

    UNSCOPED_INFO("an extra target takes its own format and the other slots keep the first target's");
    auto mrt                     = ClearPass({ Rect(0, kSize, { 1, 0, 1, 1 }, 0b10) });
    mrt.target.extraColorTargets = 1;
    mrt.target.extraFormats[0]   = NativeDrawReplayTargetFormat::Rgb10a2;
    REQUIRE(rig.executor->Execute(FrameOf({ mrt }), collect).submitted);
    const auto rgba = rig.ReadMany(TargetDesc(NativeTextureFormat::Rgba8), 3);
    const auto wide = rig.ReadMany(TargetDesc(NativeTextureFormat::Rgb10a2), 1);
    CHECK(CountAt(rgba, 32, 32, 0) == 3);
    // R 1023, G 0, B 1023, A 3.
    CHECK(At(wide[0], 32, 32) == 0xFFF003FF);

    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(rig.executor->InFlight() == 0);
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_texture_counts_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    const auto collect = [](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
    };

    UNSCOPED_INFO("passes of one shape share one set of four attachments, as the raw executor's clear pass does");
    const auto before = rig.executor->Stats().texturesTaken;
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({ Rect(0, kSize, { 1, 0, 0, 1 }) }), ClearPass({ Rect(0, kSize / 2, { 1, 0, 1, 1 }) }), ClearPass({}), ClearPass({}, true) }), collect).submitted);
    CHECK(rig.executor->Stats().texturesTaken - before == 4);
    UNSCOPED_INFO("a pass that is not preserved clears the reused attachments again");
    const auto all = rig.ReadMany(TargetDesc(), 4);
    CHECK(CountAt(all, 8, 32, 0) == 4);
    CHECK(CountAt(all, 56, 32, 0) == 4);

    UNSCOPED_INFO("a reused set still shows the clears of its last pass over a fresh zero fill");
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({ Rect(0, kSize, { 1, 0, 0, 1 }) }), ClearPass({ Rect(0, kSize / 2, { 1, 0, 1, 1 }) }) }), collect).submitted);
    const auto reused = rig.ReadMany(TargetDesc(), 4);
    CHECK(CountAt(reused, 8, 32, kMagenta) == 1);
    CHECK(CountAt(reused, 56, 32, kRed) == 0);
    CHECK(CountAt(reused, 56, 32, 0) == 4);

    UNSCOPED_INFO("a pass of another extent takes a set of its own, and depth is shared within a shape");
    auto narrow                = ClearPass({ Rect(0, kSize / 2, { 1, 0, 0, 1 }) });
    narrow.target.width        = kSize / 2;
    narrow.target.height       = kSize / 2;
    narrow.clears[0].rectangle = { 0, 0, std::int32_t(kSize / 2), std::int32_t(kSize / 2) };
    auto withDepth             = ClearPass({ Rect(0, kSize, { 0, 1, 0, 1 }) });
    withDepth.clears[0].depth  = true;
    auto       withDepthAgain  = withDepth;
    const auto taken           = rig.executor->Stats().texturesTaken;
    REQUIRE(rig.executor->Execute(FrameOf({ withDepth, withDepthAgain, narrow }), collect).submitted);
    // Four color and one depth for the first shape, four color for the second.
    CHECK(rig.executor->Stats().texturesTaken - taken == 9);
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

TEST_CASE("native_plume_executor_depth_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    const auto collect = [](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
    };
    const auto depthClear = [](bool depth, bool stencil, float depthValue, std::uint8_t stencilValue)
    {
        NativeRenderFramePass::Clear clear;
        clear.rectangle    = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
        clear.depth        = depth;
        clear.stencil      = stencil;
        clear.depthValue   = depthValue;
        clear.stencilValue = stencilValue;
        return clear;
    };

    UNSCOPED_INFO("explicit depth and stencil values reach the depth texture, and the probe tells a wrong value from the right one");
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({ depthClear(true, true, 0.25F, 7) }) }), collect).submitted);
    CHECK(rig.DepthStencilEquals(0.25F, 7));
    CHECK(!rig.DepthStencilEquals(0.5F, 7));
    CHECK(!rig.DepthStencilEquals(0.25F, 8));

    UNSCOPED_INFO("a stencil-only clear leaves the depth the pass started at, which is 1.0");
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({ depthClear(false, true, 0.25F, 5) }) }), collect).submitted);
    CHECK(rig.DepthStencilEquals(1.0F, 5));
    CHECK(!rig.DepthStencilEquals(0.25F, 5));

    UNSCOPED_INFO("a depth-only clear leaves stencil at zero");
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({ depthClear(true, false, 0.75F, 9) }) }), collect).submitted);
    CHECK(rig.DepthStencilEquals(0.75F, 0));
    CHECK(!rig.DepthStencilEquals(0.75F, 9));

    UNSCOPED_INFO("a preserving pass that first needs depth attaches one, starts it at 1.0 and zero and then clears it");
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({ Rect(0, kSize, { 1, 0, 0, 1 }) }), ClearPass({ depthClear(true, true, 0.75F, 3) }, true) }), collect).submitted);
    CHECK(rig.DepthStencilEquals(0.75F, 3));
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({ Rect(0, kSize, { 1, 0, 0, 1 }) }), ClearPass({ depthClear(false, true, 0.0F, 4) }, true) }), collect).submitted);
    CHECK(rig.DepthStencilEquals(1.0F, 4));
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

TEST_CASE("native_plume_executor_retire_order_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    std::vector<std::uint64_t> order;
    Rig                        rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");

    const auto collect = [&](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
        order.push_back(outcome.value);
    };
    for (std::uint32_t frame = 0; frame < 3; ++frame)
        REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({ Rect(0, kSize, { 1, 0, 1, 1 }) }) }), collect).submitted);
    CHECK(rig.executor->InFlight() + order.size() == 3);

    UNSCOPED_INFO("completions run from Retire, oldest first, each once");
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    REQUIRE(order.size() == 3);
    CHECK((order[0] == 1 && order[1] == 2 && order[2] == 3));
    CHECK(rig.executor->Retire(false, {}).retired == 0);
    CHECK(rig.executor->Stats().framesSubmitted == 3);
    CHECK(rig.executor->Stats().framesRetired == 3);

    UNSCOPED_INFO("the timeline interface reports the completed values");
    CHECK(rig.executor->Timeline().Completed() >= 3);

    UNSCOPED_INFO("lists of retired batches serve later frames");
    const auto created = rig.executor->Stats().recordersCreated;
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({}) }), collect).submitted);
    CHECK(rig.executor->Stats().recordersCreated == created);
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));

    UNSCOPED_INFO("a cap of one in flight retires the first batch before the second submits");
    std::vector<std::uint64_t> cappedOrder;
    Rig                        capped;
    NativePlumeExecutorOptions options;
    options.maxInFlight = 1;
    REQUIRE(capped.Open(options));
    const auto cappedCollect = [&](const NativePlumeFrameOutcome& outcome)
    {
        cappedOrder.push_back(outcome.value);
    };
    REQUIRE(capped.executor->Execute(FrameOf({ ClearPass({}) }), cappedCollect).submitted);
    REQUIRE(capped.executor->Execute(FrameOf({ ClearPass({}) }), cappedCollect).submitted);
    REQUIRE(cappedOrder.size() >= 1);
    CHECK(cappedOrder[0] == 1);
    CHECK(capped.executor->InFlight() <= 1);
    CHECK(capped.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(cappedOrder.size() == 2);
}

TEST_CASE("native_plume_executor_discard_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    NativePlumeCallCounts counts{};
    int                   completions = 0;
    Rig                   rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");

    rig.executor->SetCallCountsForTest(&counts);
    const auto collect = [&](const NativePlumeFrameOutcome&)
    {
        ++completions;
    };
    const auto valid = [&]
    {
        return FrameOf({ ClearPass({ Rect(0, kSize, { 1, 0, 1, 1 }) }) });
    };

    REQUIRE(rig.executor->Execute(valid(), collect).submitted);
    const std::size_t barriersPerFrame = Barriers(counts);
    REQUIRE(barriersPerFrame > 0);
    REQUIRE(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(completions == 1);

    UNSCOPED_INFO("the second pass preserves attachments of another target, so the first pass's recording is dropped");
    auto bad                   = FrameOf({ ClearPass({ Rect(0, kSize, { 1, 0, 0, 1 }) }), ClearPass({ Rect(0, kSize, { 0, 1, 0, 1 }) }, true) });
    bad.passes[1].target.width = kSize / 2;
    const auto destroyedBefore = rig.executor->Resources().TexturesDestroyed();
    const auto failed          = rig.executor->Execute(bad, collect);
    CHECK(!failed.submitted);
    CHECK(failed.value == 0);
    CHECK(failed.error.find("preserved attachments of another target") != std::string::npos);
    UNSCOPED_INFO("the four textures the dropped list transitioned are destroyed, not pooled");
    CHECK(rig.executor->Resources().TexturesDestroyed() == destroyedBefore + 4);
    CHECK(rig.executor->InFlight() == 0);

    UNSCOPED_INFO("the next frame declares its barriers again and takes the next value");
    counts          = {};
    const auto next = rig.executor->Execute(valid(), collect);
    REQUIRE(next.submitted);
    CHECK(next.value == 2);
    CHECK(Barriers(counts) == barriersPerFrame);
    REQUIRE(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    UNSCOPED_INFO("the dropped frame's completion never ran");
    CHECK(completions == 2);

    UNSCOPED_INFO("a refused frame records nothing and takes no value");
    auto resolved = valid();
    resolved.passes[0].resolves.emplace_back();
    resolved.passes[0].resolves.back().readback = true;
    counts                                      = {};
    const auto none                             = rig.executor->Execute(resolved, collect);
    CHECK(!none.submitted);
    CHECK(none.error == "terminal native frame cannot return resolve readbacks");
    CHECK(rig.executor->Stats().framesRefused == 1);
    CHECK(counts[static_cast<std::size_t>(NativePlumeCall::Begin)] == 0);
    const auto after = rig.executor->Execute(valid(), collect);
    REQUIRE(after.submitted);
    CHECK(after.value == 3);
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

TEST_CASE("native_plume_executor_queue_token_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    std::atomic<int> done{ 0 };
    Rig              rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    auto second = NativePlumeExecutor::Create(*rig.device);
    REQUIRE(second.object);
    UNSCOPED_INFO("each executor names its own queue, and the name is stable across submissions");
    const void* token = rig.executor->QueueToken();
    CHECK(token != nullptr);
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({}) }), {}).submitted);
    REQUIRE(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(rig.executor->QueueToken() == token);
    CHECK(rig.executor->QueueToken() == static_cast<const void*>(&rig.executor->Queue()));
    CHECK(rig.executor->QueueToken() != second.object->QueueToken());

    UNSCOPED_INFO("an executor with frames in flight waits for them when destroyed");
    const auto count = [&](const NativePlumeFrameOutcome& outcome)
    {
        done += outcome.success ? 1 : 0;
    };
    for (int frame = 0; frame < 2; ++frame)
        REQUIRE(second.object->Execute(FrameOf({ ClearPass({}) }), count).submitted);
    second.object.reset();
    CHECK(done == 2);
}

TEST_CASE("native_plume_executor_shutdown_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    std::vector<NativePlumeFrameOutcome> seen, impatientSeen;
    Rig                                  rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");

    UNSCOPED_INFO("a frame with no completion still counts as retired");
    REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({}) }), {}).submitted);
    REQUIRE(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(rig.executor->Stats().framesRetired == 1);

    UNSCOPED_INFO("a device that is not lost is not reported lost by an idle Retire");
    CHECK(!rig.executor->Retire(false, {}).lost);
    CHECK(!rig.executor->Lost());

    const auto collect = [&](const NativePlumeFrameOutcome& outcome)
    {
        seen.push_back(outcome);
    };
    for (int frame = 0; frame < 3; ++frame)
        REQUIRE(rig.executor->Execute(FrameOf({ ClearPass({}) }), collect).submitted);
    // A signal taken straight from the timeline is not a frame; shutdown must
    // still wait for it.
    for (int signal = 0; signal < 3; ++signal)
        REQUIRE(rig.executor->PlumeTimeline().Signal().value != 0);
    UNSCOPED_INFO("a shutdown that proves the queue idle releases everything and every completion ran once with success");
    CHECK(rig.executor->Shutdown());
    CHECK(!rig.executor->Leaked());
    REQUIRE(seen.size() == 3);
    for (const auto& outcome : seen)
        CHECK(outcome.success);
    UNSCOPED_INFO("it is idempotent, and afterwards frames are refused");
    CHECK(rig.executor->Shutdown());
    const auto refused = rig.executor->Execute(FrameOf({ ClearPass({}) }), collect);
    CHECK(!refused.submitted);
    CHECK(refused.error == "native plume executor shut down");
    CHECK(seen.size() == 3);
    UNSCOPED_INFO("after a shutdown nothing is pending and nothing dereferences released objects");
    CHECK(rig.executor->Drain({}));
    const auto idleRetire = rig.executor->Retire(true, {});
    CHECK((idleRetire.retired == 0 && !idleRetire.lost && !idleRetire.timedOut));
    CHECK(rig.executor->QueueToken() == nullptr);
    CHECK(rig.executor->InFlight() == 0);

    // With no time to wait the drain may or may not prove the queue idle; either
    // way each completion runs exactly once, a failure carries the reason, and
    // the result says whether objects were leaked. A deterministic unproven
    // drain needs a scripted device and is not tested.
    Rig                        impatient;
    NativePlumeExecutorOptions options;
    options.waitTimeout = std::chrono::milliseconds(0);
    REQUIRE(impatient.Open(options));
    const auto impatientCollect = [&](const NativePlumeFrameOutcome& outcome)
    {
        impatientSeen.push_back(outcome);
    };
    for (int frame = 0; frame < 3; ++frame)
        REQUIRE(impatient.executor->Execute(FrameOf({ ClearPass({}) }), impatientCollect).submitted);
    const bool idle = impatient.executor->Shutdown();
    CHECK(idle == !impatient.executor->Leaked());
    REQUIRE(impatientSeen.size() == 3);
    // Completions that ran in order: the batches the drain retired succeeded,
    // and every one after them was failed with a reason.
    std::size_t failures   = 0;
    bool        sawFailure = false;
    for (const auto& outcome : impatientSeen)
    {
        if (!outcome.success)
        {
            ++failures;
            sawFailure = true;
            CHECK(!outcome.error.empty());
        }
        else
            CHECK(!sawFailure);
    }
    if (idle)
        CHECK(failures == 0);
    else
        CHECK(failures >= 1);
    if (!idle)
    {
        // The owner of a leaked executor leaks the device too.
        (void)impatient.device.release();
        (void)impatient.iface.release();
    }
}

TEST_CASE("native_plume_executor_draws_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    int        completions = 0;
    const auto collect     = [&](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
        ++completions;
    };
    const auto run = [&](std::vector<NativeRenderFramePass> passes)
    {
        REQUIRE(rig.executor->Execute(Checked(std::move(passes)), collect).submitted);
        return rig.ReadMany(TargetDesc(), 4);
    };

    UNSCOPED_INFO("each draw has its own constants: the second is moved a whole screen right by its vertex offset, and each has its own color");
    auto left        = Quad({ -1, -0.5F, -1, 1 }, 51 / 255.0F, 102 / 255.0F, 153 / 255.0F);
    left.clearColor  = { 10, 20, 30, 255 };
    auto right       = Quad({ -1, -0.5F, -1, 1 }, 1, 0, 0);
    right.clearColor = { 99, 99, 99, 255 };
    SetFloats(right.vertexConstants, 1.0F, 0, 0, 0);
    const auto created = rig.executor->Resources().Stats().pipelinesCreated;
    const auto before  = rig.executor->Stats();
    auto       all     = run({ DrawPass({ left, right }) });
    const auto after   = rig.executor->Stats();
    CHECK(after.drawsRecorded - before.drawsRecorded == 2);
    CHECK(after.batchesSubmitted - before.batchesSubmitted == 1);
    CHECK(after.batchSplits == before.batchSplits);
    UNSCOPED_INFO("the first draw's clear color fills all four slots; RT0 holds the draws and the unbound slots stay clear");
    CHECK(CountAt(all, 8, 32, Word(51, 102, 153, 255)) == 1);
    CHECK(CountAt(all, 8, 32, Word(10, 20, 30, 255)) == 3);
    CHECK(CountAt(all, 40, 32, kRed) == 1);
    CHECK(CountAt(all, 40, 32, Word(10, 20, 30, 255)) == 3);
    CHECK(CountAt(all, 24, 32, Word(10, 20, 30, 255)) == 4);
    CHECK(CountAt(all, 56, 32, Word(10, 20, 30, 255)) == 4);
    UNSCOPED_INFO("two draws of one shader pair and state build one pipeline");
    CHECK(rig.executor->Resources().Stats().pipelinesCreated - created == 1);

    UNSCOPED_INFO("a later frame finds the pipeline in the cache");
    const auto hits = rig.executor->Resources().Stats().pipelineHits;
    all             = run({ DrawPass({ left }) });
    CHECK(rig.executor->Resources().Stats().pipelinesCreated - created == 1);
    CHECK(rig.executor->Resources().Stats().pipelineHits > hits);
    CHECK(CountAt(all, 8, 32, Word(51, 102, 153, 255)) == 1);
    CHECK(CountAt(all, 40, 32, Word(10, 20, 30, 255)) == 4);

    UNSCOPED_INFO("a draw after explicit clears keeps them: the clear fills slot 0 over a zero fill");
    all = run({ [&]
                {
                    auto pass   = DrawPass({ left });
                    pass.clears = { Rect(0, kSize, { 0, 0, 1, 1 }) };
                    return pass;
                }() });
    CHECK(CountAt(all, 8, 32, Word(51, 102, 153, 255)) == 1);
    CHECK(CountAt(all, 40, 32, Word(0, 0, 255, 255)) == 1);
    CHECK(CountAt(all, 40, 32, 0) == 3);

    UNSCOPED_INFO("a preserving pass draws over what the pass before it left");
    all = run({ ClearPass({ Rect(0, kSize, { 1, 0, 0, 1 }) }), DrawPass({ left }, true) });
    CHECK(CountAt(all, 8, 32, Word(51, 102, 153, 255)) == 1);
    CHECK(CountAt(all, 40, 32, kRed) == 1);
    CHECK(CountAt(all, 40, 32, 0) == 3);

    UNSCOPED_INFO("a pass without a preserve starts every slot at its first draw's clear color again");
    all = run({ DrawPass({ right }) });
    CHECK(CountAt(all, 40, 32, kRed) == 1);
    CHECK(CountAt(all, 8, 32, Word(99, 99, 99, 255)) == 4);

    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(completions == 5);
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_depth_draws_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    const auto collect = [](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
    };

    UNSCOPED_INFO("the first draw that tests depth attaches a depth texture started at the recipe's clear; a later draw fails its test where an earlier one wrote closer");
    auto closer                = Quad({ -1, 0, -1, 1, 0.5F }, 1, 0, 0);
    closer.clearColor          = { 0, 0, 0, 255 };
    closer.depth.enabled       = true;
    closer.depth.writeEnabled  = true;
    closer.depth.compare       = 8;
    auto farther               = Quad({ -1, 1, -1, 1, 0.75F }, 0, 1, 0);
    farther.depth.enabled      = true;
    farther.depth.writeEnabled = true;
    farther.depth.compare      = 2;
    const auto taken           = rig.executor->Stats().texturesTaken;
    REQUIRE(rig.executor->Execute(Checked({ DrawPass({ closer, farther }) }), collect).submitted);
    // Four color and one depth.
    CHECK(rig.executor->Stats().texturesTaken - taken == 5);
    auto all = rig.ReadMany(TargetDesc(), 4);
    CHECK(CountAt(all, 16, 32, kRed) == 1);
    CHECK(CountAt(all, 48, 32, Word(0, 255, 0, 255)) == 1);

    UNSCOPED_INFO("depth starts again at 1.0 in the next frame, so the far draw alone passes everywhere");
    REQUIRE(rig.executor->Execute(Checked({ DrawPass({ farther }) }), collect).submitted);
    all = rig.ReadMany(TargetDesc(), 4);
    CHECK(CountAt(all, 16, 32, Word(0, 255, 0, 255)) == 1);
    CHECK(CountAt(all, 48, 32, Word(0, 255, 0, 255)) == 1);

    UNSCOPED_INFO("a draw without depth before the first depth draw of a pass keeps its pixels where the depth draw does not cover them");
    auto color = Quad({ -1, 1, -1, 1, 0.5F }, 0, 0, 1);
    REQUIRE(rig.executor->Execute(Checked({ DrawPass({ color, closer }) }), collect).submitted);
    all = rig.ReadMany(TargetDesc(), 4);
    CHECK(CountAt(all, 16, 32, kRed) == 1);
    CHECK(CountAt(all, 48, 32, Word(0, 0, 255, 255)) == 1);
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

TEST_CASE("native_plume_executor_textures_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    const auto collect = [](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
    };

    UNSCOPED_INFO("a 4x4 texture of distinct texels, point sampled across the target at the vertex coordinate");
    std::vector<std::uint8_t> texels;
    for (std::uint32_t y = 0; y < 4; ++y)
        for (std::uint32_t x = 0; x < 4; ++x)
            texels.insert(texels.end(), { std::uint8_t(x * 60 + 10), std::uint8_t(y * 60 + 10), 0, 255 });
    auto sampled            = Quad({}, 0, 0, 0);
    sampled.pixelShaderDxil = SampleShader();
    SetTexture(sampled, std::make_shared<const std::vector<std::uint8_t>>(texels), 4, 1, NativeDrawReplayTextureDimension::Texture2D);
    const auto before = rig.executor->Stats();
    REQUIRE(rig.executor->Execute(Checked({ DrawPass({ sampled }) }), collect).submitted);
    auto all = rig.ReadMany(TargetDesc(), 4);
    CHECK(rig.executor->Stats().textureUploads - before.textureUploads == 1);
    for (std::uint32_t y : { 2U, 20U, 40U, 58U })
        for (std::uint32_t x : { 2U, 20U, 40U, 58U })
            CHECK(CountAt(all, x, y, Word((x / 16) * 60 + 10, (y / 16) * 60 + 10, 0, 255)) == 1);

    UNSCOPED_INFO("mip levels reach the texture, a swizzle reaches its view, and four draws of one payload upload it once");
    std::vector<std::uint8_t> chain;
    for (const auto& [count, color] : std::vector<std::pair<int, std::array<std::uint8_t, 3>>>{ { 16, { 255, 0, 0 } }, { 4, { 0, 255, 0 } }, { 1, { 0, 0, 255 } } })
        for (int texel = 0; texel < count; ++texel)
            chain.insert(chain.end(), { color[0], color[1], color[2], 255 });
    const auto                          payload = std::make_shared<const std::vector<std::uint8_t>>(chain);
    std::vector<NativeDrawReplayRecipe> draws;
    for (int tile = 0; tile < 4; ++tile)
    {
        auto draw            = Quad({ -1 + 0.5F * float(tile), -0.5F + 0.5F * float(tile), -1, 1 }, float(tile < 3 ? tile : 0), 0, 0);
        draw.pixelShaderDxil = LoadShader();
        SetTexture(draw, payload, 4, 3, NativeDrawReplayTextureDimension::Texture2D, tile == 3 ? std::array<std::uint8_t, 4>{ 2, 1, 0, 3 } : std::array<std::uint8_t, 4>{ 0, 1, 2, 3 });
        draws.push_back(std::move(draw));
    }
    const auto chained = rig.executor->Stats();
    REQUIRE(rig.executor->Execute(Checked({ DrawPass(draws) }), collect).submitted);
    all = rig.ReadMany(TargetDesc(), 4);
    CHECK(CountAt(all, 8, 32, Word(255, 0, 0, 255)) == 1);
    CHECK(CountAt(all, 24, 32, Word(0, 255, 0, 255)) == 1);
    CHECK(CountAt(all, 40, 32, Word(0, 0, 255, 255)) == 1);
    UNSCOPED_INFO("the fourth tile reads mip 0 through a red-blue swap");
    CHECK(CountAt(all, 56, 32, Word(0, 0, 255, 255)) == 1);
    CHECK(rig.executor->Stats().textureUploads - chained.textureUploads == 1);
    CHECK(rig.executor->Stats().textureUploadReuses - chained.textureUploadReuses == 3);

    UNSCOPED_INFO("a cube texture takes its six faces in order");
    std::vector<std::uint8_t> faces;
    for (std::uint32_t face = 0; face < 6; ++face)
        for (int texel = 0; texel < 16; ++texel)
            faces.insert(faces.end(), { std::uint8_t(20 + face * 40), std::uint8_t(255 - face * 40), std::uint8_t(face * 10), 255 });
    const auto                          cube             = std::make_shared<const std::vector<std::uint8_t>>(faces);
    const float                         directions[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
    std::vector<NativeDrawReplayRecipe> tiles;
    for (int face = 0; face < 6; ++face)
    {
        auto draw            = Quad({ -1 + 0.25F * float(face), -0.75F + 0.25F * float(face), -1, 1 }, directions[face][0], directions[face][1], directions[face][2]);
        draw.pixelShaderDxil = CubeShader();
        SetTexture(draw, cube, 4, 1, NativeDrawReplayTextureDimension::TextureCube);
        tiles.push_back(std::move(draw));
    }
    REQUIRE(rig.executor->Execute(Checked({ DrawPass(tiles) }), collect).submitted);
    all = rig.ReadMany(TargetDesc(), 4);
    for (std::uint32_t face = 0; face < 6; ++face)
        CHECK(CountAt(all, 8 * face + 4, 32, Word(20 + face * 40, 255 - face * 40, face * 10, 255)) == 1);
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

// A one-pixel quad at cell index % 4096 of the 64x64 target, in a color that names
// the draw: red is the index modulo 256 and green the rest. Unwritten cells keep
// the first draw's clear color, which no draw's color equals.
NativeDrawReplayRecipe Cell(std::size_t index)
{
    const std::uint32_t cell = index % (kSize * kSize), x = cell % kSize, y = cell / kSize;
    const float         step = 2.0F / float(kSize);
    Area                area;
    area.left       = -1.0F + step * float(x);
    area.right      = area.left + step;
    area.top        = 1.0F - step * float(y);
    area.bottom     = area.top - step;
    auto draw       = Quad(area, float(index & 255) / 255.0F, float((index >> 8) & 255) / 255.0F, 0);
    draw.clearColor = { 7, 7, 7, 255 };
    return draw;
}

std::vector<NativeDrawReplayRecipe> Cells(std::size_t first, std::size_t count)
{
    std::vector<NativeDrawReplayRecipe> draws;
    for (std::size_t index = first; index < first + count; ++index)
        draws.push_back(Cell(index));
    return draws;
}

// The image the first `draws` cells leave in slot 0, and the clear in the others.
std::vector<std::uint32_t> Painted(std::size_t draws)
{
    std::vector<std::uint32_t> image(std::size_t(kSize) * kSize, Word(7, 7, 7, 255));
    for (std::size_t index = 0; index < draws; ++index)
        image[index % image.size()] = Word(index & 255, (index >> 8) & 255, 0, 255);
    return image;
}

// Exactly one slot holds the painted image and the other three hold the clear.
void CheckPainted(const std::vector<std::vector<std::uint32_t>>& all, std::size_t draws)
{
    const auto                       painted = Painted(draws);
    const std::vector<std::uint32_t> clear(painted.size(), Word(7, 7, 7, 255));
    std::size_t                      drawn = 0, cleared = 0, differing = 0;
    for (const auto& words : all)
    {
        drawn += words == painted;
        cleared += words == clear;
        if (words != painted && words != clear)
            ++differing;
    }
    UNSCOPED_INFO(std::format("{} draws: {} slots hold the painted image, {} the clear, {} neither", draws, drawn, cleared, differing));
    CHECK(drawn == 1);
    CHECK(cleared == 3);
}

TEST_CASE("native_plume_executor_batch_splits_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    int        completions = 0;
    const auto collect     = [&](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
        ++completions;
    };

    {
        UNSCOPED_INFO("a ring large enough that only the command bound can end a list");
        NativePlumeExecutorOptions options;
        options.resources.uploadBytes = 64ULL * 1024 * 1024;
        Rig rig;
        REQUIRE(rig.Open(options));
        const auto run = [&](std::vector<NativeRenderFramePass> passes, std::size_t draws)
        {
            const auto before = rig.executor->Stats();
            REQUIRE(rig.executor->Execute(Checked(std::move(passes)), collect).submitted);
            CheckPainted(rig.ReadMany(TargetDesc(), 4), draws);
            const auto after = rig.executor->Stats();
            CHECK(after.drawsRecorded - before.drawsRecorded == draws);
            CHECK(after.framesSubmitted - before.framesSubmitted == 1);
            const auto splits = after.batchSplits - before.batchSplits;
            CHECK(after.batchesSubmitted - before.batchesSubmitted == splits + 1);
            return splits;
        };
        UNSCOPED_INFO("the raw executor keeps 4096 commands in a list: a pass of 4096 draws, and 4096 over two passes, make one list");
        CHECK(run({ DrawPass(Cells(0, 4096)) }, 4096) == 0);
        CHECK(run({ DrawPass(Cells(0, 2048)), DrawPass(Cells(2048, 2048), true) }, 4096) == 0);
        UNSCOPED_INFO("the 4097th command starts a second list, whichever pass it is in, and what the first list drew survives");
        CHECK(run({ DrawPass(Cells(0, 4096)), DrawPass(Cells(4096, 1), true) }, 4097) == 1);
        CHECK(run({ DrawPass(Cells(0, 2048)), DrawPass(Cells(2048, 2049), true) }, 4097) == 1);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
        UNSCOPED_INFO("one frame, one completion, whatever the lists");
        CHECK(completions == 4);
    }

    {
        UNSCOPED_INFO("a ring that cannot hold the frame's uploads submits the list so far and goes on; every draw lands once");
        NativePlumeExecutorOptions options;
        options.resources.uploadBytes = 256 * 1024;
        Rig rig;
        REQUIRE(rig.Open(options));
        const auto before = rig.executor->Stats();
        REQUIRE(rig.executor->Execute(Checked({ DrawPass(Cells(0, 600)) }), collect).submitted);
        CheckPainted(rig.ReadMany(TargetDesc(), 4), 600);
        CHECK(rig.executor->Stats().batchSplits - before.batchSplits >= 1);
        CHECK(rig.executor->Stats().framesSubmitted - before.framesSubmitted == 1);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
        CHECK(completions == 5);

        UNSCOPED_INFO("a draw the ring could never hold is refused by name and takes no value");
        auto huge = Quad({}, 1, 1, 1);
        huge.vertexData.resize(300 * 1024);
        const auto failed = rig.executor->Execute(FrameOf({ DrawPass({ huge }) }), collect);
        CHECK(!failed.submitted);
        CHECK(failed.error == "native plume executor cannot record a draw the upload ring cannot hold");

        UNSCOPED_INFO("a frame that fails after a list was queued is dropped without a completion, and the executor goes on");
        auto series = Cells(0, 600);
        series.push_back(huge);
        const auto dropped = rig.executor->Execute(FrameOf({ DrawPass(series) }), collect);
        CHECK(!dropped.submitted);
        CHECK(dropped.error == "native plume executor cannot record a draw the upload ring cannot hold");
        CHECK(rig.executor->Execute(Checked({ DrawPass(Cells(0, 2)) }), collect).submitted);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
        CHECK(completions == 6);
        CHECK(!rig.executor->Lost());
        CHECK(rig.executor->Shutdown());
    }
}

TEST_CASE("native_plume_executor_pipeline_memo_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    using Payload      = std::shared_ptr<const std::vector<std::uint8_t>>;
    const auto collect = [](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
    };
    const Payload                                        vertex   = std::make_shared<const std::vector<std::uint8_t>>(VertexShader());
    Payload                                              flat     = std::make_shared<const std::vector<std::uint8_t>>(FlatShader());
    const Payload                                        swapped  = std::make_shared<const std::vector<std::uint8_t>>(Compile("cbuffer Pixel : register(b1, space4) { float4 color; };\n"
                                                                                                                              "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return color.bgra; }",
                                                                                                                              "ps_5_1"));
    const std::weak_ptr<const std::vector<std::uint8_t>> flatWeak = flat, swappedWeak = swapped;

    NativePlumeExecutorOptions options;
    options.resources.uploadBytes = 256 * 1024;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");

    // A frame of cells whose draws hold the given shader payloads and no shader bytes of their own.
    const auto run = [&](const Payload& v, const Payload& p, bool blended, std::size_t count = 8)
    {
        std::vector<NativeDrawReplayRecipe> draws;
        for (auto& draw : Cells(0, count))
        {
            draw.sharedVertexShaderDxil = v;
            draw.sharedPixelShaderDxil  = p;
            draw.vertexShaderDxil.clear();
            draw.pixelShaderDxil.clear();
            if (blended)
            {
                draw.blend.enabled          = true;
                draw.blend.sourceColor      = NativeDrawReplayBlendFactor::SourceAlpha;
                draw.blend.destinationColor = NativeDrawReplayBlendFactor::InverseSourceAlpha;
            }
            draws.push_back(std::move(draw));
        }
        REQUIRE(rig.executor->Execute(Checked({ DrawPass(draws) }), collect).submitted);
        return rig.ReadMany(TargetDesc(), 4);
    };
    const auto created = [&]
    {
        return rig.executor->Resources().Stats().pipelinesCreated;
    };
    const auto hits = [&]
    {
        return rig.executor->Resources().Stats().pipelineHits;
    };

    UNSCOPED_INFO("one pipeline serves a frame and the frames after it, found without asking the resources again");
    const auto first = created();
    const auto asked = hits();
    CheckPainted(run(vertex, flat, false), 8);
    CheckPainted(run(vertex, flat, false), 8);
    CHECK(created() - first == 1);
    CHECK(hits() == asked);

    UNSCOPED_INFO("the same payloads with another state are another pipeline, and both are remembered");
    CheckPainted(run(vertex, flat, true), 8);
    CHECK(created() - first == 2);
    CheckPainted(run(vertex, flat, true), 8);
    CheckPainted(run(vertex, flat, false), 8);
    CHECK(created() - first == 2);
    CHECK(hits() == asked);

    UNSCOPED_INFO("each remembered entry owns its payloads (two entries here): with the caller's reference gone they are still alive");
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(flatWeak.use_count() == 3);
    flat.reset();
    CHECK(flatWeak.use_count() == 2);

    UNSCOPED_INFO("another pixel payload is held beside the first, whatever the bytes held: nothing drops the table");
    const auto swappedRun = run(vertex, swapped, false);
    CHECK(CountAt(swappedRun, 5, 0, Word(0, 0, 5, 255)) == 1);
    CHECK(created() - first == 3);
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(flatWeak.use_count() == 2);
    CHECK(swappedWeak.use_count() == 2);

    UNSCOPED_INFO("a payload at another address is found again by its bytes, with no new pipeline");
    flat = std::make_shared<const std::vector<std::uint8_t>>(FlatShader());
    CheckPainted(run(vertex, flat, false), 8);
    CHECK(created() - first == 3);
    CHECK(hits() - asked >= 1);

    UNSCOPED_INFO("shutdown releases what the table held");
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(rig.executor->Shutdown());
    CHECK(swappedWeak.use_count() == 1);
    CHECK(flatWeak.expired());
}

TEST_CASE("native_plume_executor_ring_fit_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    const auto collect = [](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
    };

    {
        UNSCOPED_INFO("a texture of exactly the ring's size fits an empty ring, and one row more is uploaded on its own");
        NativePlumeExecutorOptions options;
        options.resources.uploadBytes = 16384;
        Rig rig;
        REQUIRE(rig.Open(options));
        REQUIRE(rig.executor->Resources().UploadCapacity() == 16384);
        const auto textured = [&](std::uint32_t height)
        {
            auto draw            = Quad({}, 0, 0, 0);
            draw.pixelShaderDxil = SampleShader();
            SetTexture(draw, Solid(std::size_t(64) * height, 200, 100, 50), 64, 1, NativeDrawReplayTextureDimension::Texture2D);
            draw.textures[0].height = height;
            return draw;
        };
        // 64 texels of 4 bytes is one 256-byte row pitch, so the footprint is 256 bytes per row.
        for (const std::uint32_t height : { 60U, 64U })
        {
            UNSCOPED_INFO(std::format("a texture of {} bytes", 256 * height));
            REQUIRE(rig.executor->Execute(Checked({ DrawPass({ textured(height) }) }), collect).submitted);
            CHECK(CountAt(rig.ReadMany(TargetDesc(), 4), 32, 32, Word(200, 100, 50, 255)) == 1);
        }
        UNSCOPED_INFO("a texture past the ring is uploaded through a buffer of its own");
        REQUIRE(rig.executor->Execute(Checked({ DrawPass({ textured(65) }) }), collect).submitted);
        CHECK(CountAt(rig.ReadMany(TargetDesc(), 4), 32, 32, Word(200, 100, 50, 255)) == 1);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }

    {
        // Constants take 4096 + 3584 + 512 bytes, the vertex bytes follow at 8192, and the
        // 24 index bytes start at the next multiple of 16 after them: 224 vertex bytes end at
        // 8416 and the draw ends at 8440, 232 end at 8432 and the draw at 8456.
        UNSCOPED_INFO("a draw that ends within an empty 8448-byte ring fits, and one that ends 8 bytes past it never does");
        NativePlumeExecutorOptions options;
        options.resources.uploadBytes = 8448;
        Rig rig;
        REQUIRE(rig.Open(options));
        REQUIRE(rig.executor->Resources().UploadCapacity() == 8448);
        auto fits = Quad({}, 0, 1, 0);
        fits.vertexData.resize(224);
        REQUIRE(rig.executor->Execute(Checked({ DrawPass({ fits }) }), collect).submitted);
        CHECK(CountAt(rig.ReadMany(TargetDesc(), 4), 32, 32, Word(0, 255, 0, 255)) == 1);
        auto past = fits;
        past.vertexData.resize(232);
        const auto refused = rig.executor->Execute(FrameOf({ DrawPass({ past }) }), collect);
        CHECK(!refused.submitted);
        CHECK(refused.error == "native plume executor cannot record a draw the upload ring cannot hold");
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }
}

TEST_CASE("native_plume_executor_wait_payload_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    UNSCOPED_INFO("a completion that runs while an upload waits for the ring reallocates a payload the next frame aliases; the frame reads the payload only after the wait");
    NativePlumeExecutorOptions options;
    options.resources.uploadBytes = 16384;
    Rig rig;
    REQUIRE(rig.Open(options));
    const auto solid         = Solid(64 * 60, 200, 100, 50);
    auto       payload       = std::make_shared<std::vector<std::uint8_t>>(*solid);
    int        reallocations = 0;
    const auto reallocate    = [&](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
        std::vector<std::uint8_t> copy(*payload);
        payload->swap(copy);
        ++reallocations;
    };
    auto draw            = Quad({}, 0, 0, 0);
    draw.pixelShaderDxil = SampleShader();
    SetTexture(draw, payload, 64, 1, NativeDrawReplayTextureDimension::Texture2D);
    draw.textures[0].height = 60;
    for (int frame = 0; frame < 3; ++frame)
    {
        const auto result = rig.executor->Execute(Checked({ DrawPass({ draw }) }), reallocate);
        INFO(result.error);
        REQUIRE(result.submitted);
    }
    const auto all = rig.ReadMany(TargetDesc(), 4);
    CHECK(reallocations == 3);
    CHECK(CountAt(all, 32, 32, Word(200, 100, 50, 255)) == 1);
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_device_limits_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    const auto collect = [](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
    };
    {
        Rig rig;
        if (!rig.Open())
            SKIP("no D3D12 device is present");
        UNSCOPED_INFO("D3D12 offers every limit a draw can need, and the window is the 64 KiB a root constant buffer allows");
        const auto limits = NativePlumeDeviceDrawLimits(*rig.device);
        CHECK(limits.constantWindow == 65536);
        CHECK((limits.independentBlend && limits.depthClamp && limits.depth24Stencil8));
        CHECK(NativePlumeDrawRefusal(Quad({}, 1, 0, 0), limits) == nullptr);

        UNSCOPED_INFO("a constant block past the window is refused, and one that fills it is not");
        auto big = Quad({}, 1, 0, 0);
        big.pixelConstants.resize(65536 + 1);
        CHECK(std::string(NativePlumeDrawRefusal(big, limits)) == "a constant block larger than the constant window");
        const auto refused = rig.executor->Execute(FrameOf({ DrawPass({ big }) }), collect);
        CHECK(!refused.submitted);
        CHECK(refused.error == "native plume executor cannot record a constant block larger than the constant window");
        big.pixelConstants.resize(65536);
        CHECK(NativePlumeDrawRefusal(big, limits) == nullptr);
        CHECK(rig.executor->Execute(Checked({ DrawPass({ big }) }), collect).submitted);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }

    const auto refusedBy = [&](const std::function<void(NativePlumeDrawLimits&)>& lack, const NativeRenderFrame& frame, const char* name)
    {
        NativePlumeExecutorOptions options;
        options.drawLimits = NativePlumeDrawLimits{};
        lack(*options.drawLimits);
        Rig rig;
        REQUIRE(rig.Open(options));
        const auto result = rig.executor->Execute(frame, collect);
        UNSCOPED_INFO(name);
        CHECK(!result.submitted);
        CHECK(result.error == std::string("native plume executor cannot record ") + name);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
        CHECK(!rig.executor->Lost());
    };
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");

    UNSCOPED_INFO("a device without independent blend refuses a draw whose targets blend differently, and takes one whose targets repeat RT0's state");
    auto masked = Quad({}, 1, 0, 0);
    refusedBy([](auto& limits)
              {
                  limits.independentBlend = false;
              },
              FrameOf({ DrawPass({ masked }) }),
              "independent blend");
    auto repeated               = masked;
    repeated.maskUnboundTargets = false;
    {
        NativePlumeDrawLimits limits;
        limits.independentBlend = false;
        CHECK(NativePlumeDrawRefusal(repeated, limits) == nullptr);
    }

    UNSCOPED_INFO("a device without depth clamp refuses a draw with depth clip off");
    auto unclipped                 = Quad({}, 1, 0, 0);
    unclipped.rasterizer.depthClip = false;
    refusedBy([](auto& limits)
              {
                  limits.depthClamp = false;
              },
              FrameOf({ DrawPass({ unclipped }) }),
              "disabled depth clip");

    UNSCOPED_INFO("a device without a 24-bit depth format refuses depth tests, stencil tests and depth clears rather than run them on a stand-in");
    auto depth          = Quad({}, 1, 0, 0);
    depth.depth.enabled = true;
    refusedBy([](auto& limits)
              {
                  limits.depth24Stencil8 = false;
              },
              FrameOf({ DrawPass({ depth }) }),
              "24-bit depth and stencil");
    auto stencil            = Quad({}, 1, 0, 0);
    stencil.stencil.enabled = true;
    refusedBy([](auto& limits)
              {
                  limits.depth24Stencil8 = false;
              },
              FrameOf({ DrawPass({ stencil }) }),
              "24-bit depth and stencil");
    NativeRenderFramePass::Clear depthClear;
    depthClear.rectangle = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
    depthClear.depth     = true;
    refusedBy([](auto& limits)
              {
                  limits.depth24Stencil8 = false;
              },
              FrameOf({ ClearPass({ depthClear }) }),
              "24-bit depth and stencil");
}

namespace
{

namespace dof = rerevved::tests::depth_only_frames;
namespace mrt = rerevved::tests::mrt_frames;

struct RawRenderer
{
    NativeRendererD3D12 renderer;

    RawRenderer()
    {
        std::string error;
        const bool  started = renderer.StartDrawStream(error);
        INFO("native stream: " + error);
        REQUIRE(started);
    }

    ~RawRenderer()
    {
        renderer.Shutdown();
    }

    // The raw executor's readback words of a validated frame.
    std::vector<std::uint32_t> Words(NativeRenderFrame frame, std::uint32_t width, std::uint32_t height)
    {
        std::string error;
        const bool  valid = ValidateNativeRenderFrame(frame, error);
        INFO("frame validation: " + error);
        REQUIRE(valid);
        const auto result = renderer.SubmitRenderFrame(std::move(frame));
        INFO("raw frame: " + result.error);
        REQUIRE((result.success && result.rawRowPitch == width * 4 && result.rawOutput.size() == std::size_t(width) * height * 4));
        std::vector<std::uint32_t> words(std::size_t(width) * height);
        std::memcpy(words.data(), result.rawOutput.data(), result.rawOutput.size());
        return words;
    }
};

// A fixture frame as the executor takes it: its textures and resolves, without the
// output and the keys that retain textures for a later import, which it refuses.
NativeRenderFrame Stripped(NativeRenderFrame frame)
{
    for (auto& texture : frame.textures)
        texture.persistentKey = 0;
    frame.outputTextureId = 0;
    frame.retainOnly = frame.returnRawOutput = false;
    return frame;
}

// The description of the texture the executor makes for a declared one.
NativeTextureDesc FrameDesc(const Rig& rig, const NativeRenderFrameTexture& texture)
{
    return NativePlumeFrameTextureDesc(texture, texture.format == NativeDrawReplayTextureFormat::R32Uint && rig.executor->Device().getCapabilities().castableFormats);
}

std::size_t Mismatches(const std::vector<std::uint32_t>& left, const std::vector<std::uint32_t>& right, std::string& first, std::uint32_t width)
{
    std::size_t count = 0;
    for (std::size_t at = 0; at < left.size() && at < right.size(); ++at)
        if (left[at] != right[at] && !count++)
            first = std::format(" first at ({},{}): {:08X} against {:08X}", at % width, at / width, left[at], right[at]);
    return count + (left.size() != right.size());
}

// Whether one of the executor's slots holds the raw executor's image exactly.
void CheckSlotsHold(const char* name, const std::vector<std::uint32_t>& raw, const std::vector<std::vector<std::uint32_t>>& slots, std::uint32_t width)
{
    std::size_t best = raw.size() + 1;
    std::string first;
    for (const auto& words : slots)
    {
        std::string here;
        const auto  count = Mismatches(raw, words, here, width);
        if (count < best)
        {
            best  = count;
            first = here;
        }
    }
    UNSCOPED_INFO(std::format("{}: the closest slot differs from the raw executor in {} words{}", name, best, first));
    CHECK(best == 0);
}

std::string DrawColor(std::array<std::uint8_t, 4> code)
{
    return std::format("float4 main(float4 p:SV_Position):SV_Target0 {{ return float4({}, {}, {}, {}) / 255.0; }}", code[0], code[1], code[2], code[3]);
}

} // namespace

TEST_CASE("native_plume_executor_raw_compare_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;
    const auto  collect = [](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
    };

    // The texture the executor resolves RT0 into against the raw executor's readback of
    // it, for a frame built by the depth-only fixture: both run the same neutral frame.
    constexpr std::uint32_t kBig    = dof::kSize;
    const auto              vertex  = Compile("float4 main(float4 p:TEXCOORD0):SV_Position { return p; }", "vs_5_1");
    const auto              drawn   = Compile(DrawColor(dof::kDrawCode), "ps_5_1");
    const auto              other   = Compile(DrawColor({ 200, 30, 60, 255 }), "ps_5_1");
    const auto              half    = Compile(DrawColor({ 26, 200, 7, 128 }), "ps_5_1");
    const auto              compare = [&](const char* name, std::vector<NativeDrawReplayRecipe> draws)
    {
        auto       frame    = dof::frameOf(std::move(draws));
        const auto expected = raw.Words(frame, kBig, kBig);
        const auto desc     = FrameDesc(rig, frame.textures[0]);
        rig.Forget(desc);
        const auto before = rig.executor->Stats();
        const auto submit = rig.executor->Execute(Stripped(frame), collect);
        INFO(name << ": " << submit.error);
        REQUIRE(submit.submitted);
        CHECK(rig.executor->Stats().batchSplits == before.batchSplits);
        CHECK(rig.executor->Stats().resolvesRecorded == before.resolvesRecorded + 1);
        CheckSlotsHold(name, expected, rig.ReadMany(desc, 1), kBig);
    };
    auto occluder             = dof::occluder();
    auto color                = dof::colorDraw();
    occluder.vertexShaderDxil = color.vertexShaderDxil = vertex;
    color.pixelShaderDxil                              = drawn;
    compare("color draw alone", { color });
    compare("depth-only draw then color draw", { occluder, color });
    compare("depth-only draw alone", { occluder });

    // A stencil test: the first draw replaces the stencil with 5 on the left half, the
    // second draws only where it equals 5.
    {
        auto writer                  = dof::colorDraw();
        writer.vertexShaderDxil      = vertex;
        writer.pixelShaderDxil       = other;
        writer.pixelShaderHash       = 3;
        writer.depth.enabled         = false;
        writer.depth.writeEnabled    = false;
        writer.vertexShaderDxil      = vertex;
        writer.stencil.enabled       = true;
        writer.stencil.reference     = 5;
        writer.stencil.front.compare = writer.stencil.back.compare = 8;
        writer.stencil.front.pass = writer.stencil.back.pass = 3;
        auto tested                                          = writer;
        tested.pixelShaderDxil                               = drawn;
        tested.pixelShaderHash                               = 2;
        tested.stencil.front.compare = tested.stencil.back.compare = 3;
        tested.stencil.front.pass = tested.stencil.back.pass = 1;
        auto left                                            = dof::quad(-1, 0, 0.5F);
        writer.vertexData                                    = left.vertexData;
        compare("stencil write then stencil equal", { writer, tested });
    }

    // A blended draw over the clear color.
    {
        auto blended                   = dof::colorDraw();
        blended.vertexShaderDxil       = vertex;
        blended.pixelShaderDxil        = half;
        blended.pixelShaderHash        = 4;
        blended.depth.enabled          = false;
        blended.depth.writeEnabled     = false;
        blended.blend.enabled          = true;
        blended.blend.sourceColor      = NativeDrawReplayBlendFactor::SourceAlpha;
        blended.blend.destinationColor = NativeDrawReplayBlendFactor::InverseSourceAlpha;
        blended.blend.sourceAlpha      = NativeDrawReplayBlendFactor::One;
        blended.blend.destinationAlpha = NativeDrawReplayBlendFactor::Zero;
        compare("blended draw", { blended });
    }

    // The MRT fixture's draw and target builders at one sample: RT1 is Rgb10a2, and the
    // draw covers the left half through its scissor. Both executors resolve each target
    // to guest words.
    {
        constexpr std::uint32_t W = 256, H = 128;
        auto                    draw = mrt::mrtDraw(W, H);
        draw.sampleCount             = 1;
        draw.sampleMask              = 1;
        draw.scissor                 = { 0, 0, std::int32_t(W / 2), std::int32_t(H) };
        draw.vertexShaderDxil        = vertex;
        draw.pixelShaderDxil         = Compile("void main(float4 p:SV_Position, out float4 o0:SV_Target0, out float4 o1:SV_Target1) {"
                                               " o0 = float4(26, 200, 7, 255) / 255.0; o1 = float4(100 / 1023.0, 513 / 1023.0, 1000 / 1023.0, 2 / 3.0); }",
                                               "ps_5_1");
        const auto frameFor          = [&](std::uint64_t texture, std::uint32_t target, NativeGuestWordPacking packing)
        {
            NativeRenderFrame frame;
            frame.textures.push_back({ texture, W, H, NativeDrawReplayTextureFormat::R32Uint, 1000 + texture });
            NativeRenderFramePass pass;
            pass.draws.push_back(draw);
            pass.resolves.push_back(mrt::guestResolve(texture, false, target, packing, { 0, 0 }, W, H));
            frame.passes.push_back(std::move(pass));
            frame.outputTextureId = texture;
            frame.retainOnly = frame.returnRawOutput = true;
            return frame;
        };
        const auto words = [&](const char* name, std::uint64_t texture, std::uint32_t target, NativeGuestWordPacking packing)
        {
            const auto frame    = frameFor(texture, target, packing);
            const auto expected = raw.Words(frame, W, H);
            const auto desc     = FrameDesc(rig, frame.textures[0]);
            rig.Forget(desc);
            const auto submit = rig.executor->Execute(Stripped(frame), collect);
            INFO(name << ": " << submit.error);
            REQUIRE(submit.submitted);
            CheckSlotsHold(name, expected, rig.ReadMany(desc, 1), W);
        };
        if (rig.executor->Device().getCapabilities().castableFormats)
        {
            words("MRT RT0 words", 1, 0, NativeGuestWordPacking::Color8888);
            words("MRT RT1 words", 2, 1, NativeGuestWordPacking::Color2101010);
        }
    }
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

TEST_CASE("native_plume_executor_pipeline_memo_state_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;
    const auto  collect = [](const NativePlumeFrameOutcome& outcome)
    {
        CHECK(outcome.success);
    };

    // One pair of shared payloads, drawn opaque and blended over and over: a table that
    // keys only the payloads would give the second state the first one's pipeline.
    constexpr std::uint32_t kBig    = dof::kSize;
    const auto              vertex  = std::make_shared<const std::vector<std::uint8_t>>(Compile("float4 main(float4 p:TEXCOORD0):SV_Position { return p; }", "vs_5_1"));
    const auto              half    = std::make_shared<const std::vector<std::uint8_t>>(Compile(DrawColor({ 26, 200, 7, 128 }), "ps_5_1"));
    const auto              compare = [&](const char* name, bool blended)
    {
        auto draw                   = dof::colorDraw();
        draw.sharedVertexShaderDxil = vertex;
        draw.sharedPixelShaderDxil  = half;
        draw.vertexShaderDxil.clear();
        draw.pixelShaderDxil.clear();
        draw.pixelShaderHash        = 4;
        draw.depth.enabled          = false;
        draw.depth.writeEnabled     = false;
        draw.blend.enabled          = blended;
        draw.blend.sourceColor      = NativeDrawReplayBlendFactor::SourceAlpha;
        draw.blend.destinationColor = NativeDrawReplayBlendFactor::InverseSourceAlpha;
        draw.blend.sourceAlpha      = NativeDrawReplayBlendFactor::One;
        draw.blend.destinationAlpha = NativeDrawReplayBlendFactor::Zero;
        auto       frame            = dof::frameOf({ draw });
        const auto expected         = raw.Words(frame, kBig, kBig);
        const auto desc             = FrameDesc(rig, frame.textures[0]);
        rig.Forget(desc);
        const auto submit = rig.executor->Execute(Stripped(frame), collect);
        INFO(name << ": " << submit.error);
        REQUIRE(submit.submitted);
        CheckSlotsHold(name, expected, rig.ReadMany(desc, 1), kBig);
        return expected;
    };
    const auto created = rig.executor->Resources().Stats().pipelinesCreated;
    const auto opaque  = compare("opaque", false);
    const auto blended = compare("blended after opaque", true);
    CHECK(opaque != blended);
    CHECK(compare("opaque again", false) == opaque);
    CHECK(compare("blended again", true) == blended);
    CHECK(rig.executor->Resources().Stats().pipelinesCreated - created == 2);
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

namespace
{

// A quad over the target from left to right, with the texture coordinates the sample shader reads.
std::shared_ptr<const std::vector<std::uint8_t>> QuadVertices(float left, float right, float depth = 0.5F)
{
    const float               vertices[4][8] = { { left, -1, depth, 1, 0, 1, 0, 0 }, { left, 1, depth, 1, 0, 0, 0, 0 }, { right, 1, depth, 1, 1, 0, 0, 0 }, { right, -1, depth, 1, 1, 1, 0, 0 } };
    std::vector<std::uint8_t> bytes(sizeof(vertices));
    std::memcpy(bytes.data(), vertices, sizeof(vertices));
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
}

// A draw from a shared vertex owner, flat in color or sampling slot 0 across its quad.
NativeDrawReplayRecipe OwnedDraw(std::shared_ptr<const std::vector<std::uint8_t>> vertices, std::array<float, 4> color, const NativeDrawReplayTexture* texture = nullptr)
{
    auto draw                 = dof::colorDraw();
    draw.vertexShaderDxil     = VertexShader();
    draw.pixelShaderDxil      = texture ? SampleShader() : FlatShader();
    draw.vertexShaderHash     = 22;
    draw.pixelShaderHash      = texture ? 21 : 20;
    draw.vertexAttributeCount = 2;
    draw.vertexStrideBytes    = 32;
    draw.vertexData.clear();
    draw.sharedVertexData   = std::move(vertices);
    draw.depth.enabled      = false;
    draw.depth.writeEnabled = false;
    SetFloats(draw.vertexConstants, 0, 0, 0, 0);
    SetFloats(draw.pixelConstants, color[0], color[1], color[2], color[3]);
    if (texture)
    {
        draw.textures[0] = *texture;
        draw.textureMask = 1;
    }
    return draw;
}

// An immutable texture version whose picture differs with the seed.
NativeDrawReplayTexture VersionedTexture(std::uint8_t seed, std::uint32_t side = 16)
{
    NativeDrawReplayTexture texture;
    texture.width  = side;
    texture.height = side;
    texture.format = NativeDrawReplayTextureFormat::Rgba8;
    texture.bytes.resize(std::size_t(side) * side * 4);
    for (std::size_t texel = 0; texel < std::size_t(side) * side; ++texel)
    {
        texture.bytes[texel * 4 + 0] = std::uint8_t(texel * 5 + seed * 37);
        texture.bytes[texel * 4 + 1] = std::uint8_t(texel * 3 + seed * 11);
        texture.bytes[texel * 4 + 2] = std::uint8_t(texel / side + seed);
        texture.bytes[texel * 4 + 3] = 255;
    }
    std::string error;
    const bool  versioned = CopyNativeDrawReplayTextureVersion(texture, error);
    INFO(error);
    REQUIRE(versioned);
    return texture;
}

// Samples slot 0 and mixes in the pixel and the shared constants, so a draw that binds a constant
// range other than its own shows in the picture.
const std::vector<std::uint8_t>& ConstantSampleShader()
{
    static const auto bytes = Compile("Texture2D<float4> t : register(t0, space0);\n"
                                      "SamplerState s : register(s0, space3);\n"
                                      "cbuffer Pixel : register(b1, space4) { float4 color; };\n"
                                      "cbuffer Shared : register(b2, space4) { float4 extra; };\n"
                                      "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return t.SampleLevel(s, uv, 0) * color + extra; }",
                                      "ps_5_1");
    return bytes;
}

NativeDrawReplayRecipe ConstantDraw(std::shared_ptr<const std::vector<std::uint8_t>> vertices, const NativeDrawReplayTexture& texture)
{
    auto draw            = OwnedDraw(std::move(vertices), { 0.5F, 0.7F, 0.9F, 1 }, &texture);
    draw.pixelShaderDxil = ConstantSampleShader();
    draw.pixelShaderHash = 23;
    SetFloats(draw.sharedConstants, 0.1F, 0.05F, 0.08F, 0);
    return draw;
}

// Runs one frame through both executors and requires the same picture, keeping the executor's
// statistics from before and after the frame.
struct ResidencyRun
{
    Rig&                     rig;
    RawRenderer&             raw;
    NativePlumeExecutorStats before, after;

    std::vector<std::uint32_t> Step(const char* name, std::vector<NativeDrawReplayRecipe> draws)
    {
        auto       frame    = dof::frameOf(std::move(draws));
        const auto expected = raw.Words(frame, dof::kSize, dof::kSize);
        const auto desc     = FrameDesc(rig, frame.textures[0]);
        rig.Forget(desc);
        before            = rig.executor->Stats();
        const auto submit = rig.executor->Execute(Stripped(std::move(frame)), [](const NativePlumeFrameOutcome& outcome)
                                                  {
                                                      CHECK(outcome.success);
                                                  });
        INFO(name << ": " << submit.error);
        REQUIRE(submit.submitted);
        CheckSlotsHold(name, expected, rig.ReadMany(desc, 1), dof::kSize);
        after = rig.executor->Stats();
        return expected;
    }
};

} // namespace

TEST_CASE("native_plume_executor_texture_residency_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    RawRenderer raw;
    const auto  area = QuadVertices(-1, 1);

    std::uint64_t textureBytes = 0;
    {
        Rig rig;
        if (!rig.Open())
            SKIP("no D3D12 device is present");
        rig.executor->SetTiming(true);
        ResidencyRun run{ rig, raw };
        const auto   a = VersionedTexture(1);
        const auto   b = VersionedTexture(2);

        UNSCOPED_INFO("the first frame uploads the version into a texture the store keeps");
        const auto pictureA = run.Step("first sight of a", { OwnedDraw(area, { 1, 1, 1, 1 }, &a) });
        CHECK(run.after.textureUploads == run.before.textureUploads + 1);
        CHECK(run.after.versionTextureUploads == run.before.versionTextureUploads + 1);
        CHECK(run.after.versionTextureHits == run.before.versionTextureHits);
        textureBytes = run.after.versionTextureBytes;
        // 16x16 RGBA is 1 KiB of texels, which one 64 KiB placement granule holds.
        CHECK(textureBytes == 64 * 1024);

        UNSCOPED_INFO("a later frame samples the same version without an upload, and the picture is the same");
        CHECK(run.Step("a again", { OwnedDraw(area, { 1, 1, 1, 1 }, &a) }) == pictureA);
        CHECK(run.after.textureUploads == run.before.textureUploads);
        CHECK(run.after.versionTextureHits == run.before.versionTextureHits + 1);
        CHECK(run.after.textureStoreMatches == run.before.textureStoreMatches + 1);
        CHECK(run.after.timing.textureUploadBytes == run.before.timing.textureUploadBytes);

        UNSCOPED_INFO("a new version in the same place of the same draw shows its own texels, not the kept ones");
        const auto pictureB = run.Step("b in place of a", { OwnedDraw(area, { 1, 1, 1, 1 }, &b) });
        CHECK(pictureB != pictureA);
        CHECK(run.after.textureUploads == run.before.textureUploads + 1);
        CHECK(run.after.versionTextureHits == run.before.versionTextureHits);

        UNSCOPED_INFO("both versions stay resident: each is sampled again without an upload");
        CHECK(run.Step("a after b", { OwnedDraw(area, { 1, 1, 1, 1 }, &a) }) == pictureA);
        CHECK(run.after.textureUploads == run.before.textureUploads);
        CHECK(run.Step("b after a", { OwnedDraw(area, { 1, 1, 1, 1 }, &b) }) == pictureB);
        CHECK(run.after.textureUploads == run.before.textureUploads);

        UNSCOPED_INFO("a second draw of the frame is a repeat of the first, not another match");
        run.Step("a twice in one frame", { OwnedDraw(area, { 1, 1, 1, 1 }, &a), OwnedDraw(area, { 1, 1, 1, 1 }, &a) });
        CHECK(run.after.textureUploads == run.before.textureUploads);
        CHECK(run.after.textureStoreMatches == run.before.textureStoreMatches + 1);
        CHECK(run.after.textureUploadReuses == run.before.textureUploadReuses + 1);

        UNSCOPED_INFO("a version nothing refers to any more leaves the store at the next frame");
        {
            const auto gone = VersionedTexture(3);
            run.Step("a version that is about to expire", { OwnedDraw(area, { 1, 1, 1, 1 }, &gone) });
        }
        const auto resident = run.after.versionTextureBytes;
        run.Step("a frame after the expiry", { OwnedDraw(area, { 1, 1, 1, 1 }, &a) });
        CHECK(run.after.versionTextureEvictions == run.before.versionTextureEvictions + 1);
        CHECK(run.after.versionTextureBytes + textureBytes == resident);
        CHECK(!rig.executor->Lost());
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }

    // A store that counts far more bytes than any old cap keeps every version, and each is sampled again without an upload.
    {
        Rig rig;
        REQUIRE(rig.Open());
        rig.executor->SeamVersionTextureBytes(std::uint64_t(512) << 20);
        rig.executor->SetTiming(true);
        ResidencyRun                                 run{ rig, raw };
        const std::array<NativeDrawReplayTexture, 3> versions{ VersionedTexture(4), VersionedTexture(5), VersionedTexture(6) };
        std::array<std::vector<std::uint32_t>, 3>    pictures;
        const auto                                   show = [&](const char* name, std::size_t index)
        {
            return run.Step(name, { OwnedDraw(area, { 1, 1, 1, 1 }, &versions[index]) });
        };
        pictures[0] = show("first version", 0);
        pictures[1] = show("second version", 1);
        pictures[2] = show("third version past the old cap", 2);
        UNSCOPED_INFO("no version leaves for the bytes counted");
        CHECK(run.after.versionTextureEvictions == 0);
        CHECK(run.after.versionTextureBytes >= (std::uint64_t(512) << 20));
        CHECK((pictures[0] != pictures[1] && pictures[1] != pictures[2] && pictures[0] != pictures[2]));
        CHECK(show("second version again", 1) == pictures[1]);
        CHECK(run.after.textureUploads == run.before.textureUploads);
        CHECK(show("first version again", 0) == pictures[0]);
        CHECK(run.after.textureUploads == run.before.textureUploads);
        CHECK(show("third version again", 2) == pictures[2]);
        CHECK(run.after.textureUploads == run.before.textureUploads);
        CHECK(!rig.executor->Lost());
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }
}

TEST_CASE("native_plume_executor_idle_pool_ages_out_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    const auto                 area = QuadVertices(-1, 1);
    NativePlumeExecutorOptions options;
    options.resources.textureIdleFrames = 3;
    options.vertexResidency             = false;
    options.indexResidency              = false;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    {
        const auto gone = VersionedTexture(3);
        const auto step = rig.executor->Execute(dof::frameOf({ OwnedDraw(area, { 1, 1, 1, 1 }, &gone) }), {});
        INFO(step.error);
        REQUIRE(step.submitted);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }
    // The version expired: its stored texture goes to the pool idle at the next recording, and each presented frame ticks the pool.
    for (int frame = 0; frame < 12; ++frame)
    {
        const auto result = rig.executor->Execute(Stripped(dof::frameOf({ OwnedDraw(area, { 1, 1, 1, 1 }) })), {});
        INFO(result.error);
        REQUIRE(result.submitted);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }
    UNSCOPED_INFO("a texture nobody took for the frame limit was destroyed by age");
    CHECK(rig.executor->Resources().TexturePool().Stats().ageEvictions >= 1);
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_pool_clock_counts_presented_frames_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    const auto                 area = QuadVertices(-1, 1);
    NativePlumeExecutorOptions options;
    options.resources.textureIdleFrames = 3;
    options.vertexResidency             = false;
    options.indexResidency              = false;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    {
        const auto gone = VersionedTexture(3);
        const auto step = rig.executor->Execute(dof::frameOf({ OwnedDraw(area, { 1, 1, 1, 1 }, &gone) }), {});
        INFO(step.error);
        REQUIRE(step.submitted);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }
    const auto ages = [&]
    {
        return rig.executor->Resources().TexturePool().Stats().ageEvictions;
    };
    // A retainOnly frame is not a presented one: twelve of them do not age the pool.
    for (int frame = 0; frame < 12; ++frame)
    {
        const auto result = rig.executor->Execute(dof::frameOf({ OwnedDraw(area, { 1, 1, 1, 1 }) }), {});
        INFO(result.error);
        REQUIRE(result.submitted);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }
    UNSCOPED_INFO("retainOnly frames do not advance the pool clock");
    CHECK(ages() == 0);
    // A cancelled request is not a presented frame either.
    for (int frame = 0; frame < 12; ++frame)
    {
        const auto result = rig.executor->Execute(Stripped(dof::frameOf({ OwnedDraw(area, { 1, 1, 1, 1 }) })), {}, []
                                                  {
                                                      return true;
                                                  });
        CHECK(result.cancelled);
    }
    UNSCOPED_INFO("cancelled requests do not advance the pool clock");
    CHECK(ages() == 0);
    for (int frame = 0; frame < 12; ++frame)
    {
        const auto result = rig.executor->Execute(Stripped(dof::frameOf({ OwnedDraw(area, { 1, 1, 1, 1 }) })), {});
        INFO(result.error);
        REQUIRE(result.submitted);
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }
    UNSCOPED_INFO("presented frames do");
    CHECK(ages() >= 1);
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_store_keeps_past_old_bounds_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    // With 512 MiB counted in the store, a frame that uploads a versioned texture beside an unversioned one is
    // submitted: no byte count refuses a frame or evicts a resident version.
    const auto area  = QuadVertices(-1, 1);
    auto       plain = VersionedTexture(1);
    plain.textureVersion.reset();
    const auto                 versioned = VersionedTexture(2);
    NativePlumeExecutorOptions options;
    options.vertexResidency = false;
    options.indexResidency  = false;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    rig.executor->SeamVersionTextureBytes(std::uint64_t(512) << 20);
    std::vector<NativeDrawReplayRecipe> draws;
    draws.push_back(OwnedDraw(area, { 1, 1, 1, 1 }, &plain));
    draws.push_back(OwnedDraw(area, { 1, 1, 1, 1 }, &versioned));
    const auto result = rig.executor->Execute(dof::frameOf(std::move(draws)), {});
    INFO(result.error);
    CHECK(result.submitted);
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(rig.executor->Stats().versionTextureEvictions == 0);
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_vertex_residency_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    RawRenderer raw;
    // Four spans of 256 bytes to a chunk and two chunks: a ninth owner needs a chunk to go.
    NativePlumeExecutorOptions options;
    options.vertexResidencyLimits.chunkBytes = 1024;
    options.vertexResidencyLimits.chunkCount = 2;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    rig.executor->SetTiming(true);
    ResidencyRun run{ rig, raw };
    // Owners whose quads start further right, so that each picture is its own.
    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> owners;
    for (std::size_t index = 0; index < 9; ++index)
        owners.push_back(QuadVertices(-1.0F + 0.15F * float(index), 1));
    const auto show = [&](const char* name, std::size_t index)
    {
        return run.Step(name, { OwnedDraw(owners[index], { 0.2F, 0.6F, 0.9F, 1 }) });
    };
    const auto hits = [&]
    {
        return run.after.timing.residentHits - run.before.timing.residentHits;
    };
    const auto misses = [&]
    {
        return run.after.timing.residentMisses - run.before.timing.residentMisses;
    };
    std::vector<std::vector<std::uint32_t>> pictures;

    UNSCOPED_INFO("a buffer the table has not seen is written into a chunk, and a later frame binds it where it is");
    pictures.push_back(show("first owner", 0));
    CHECK((misses() == 1 && hits() == 0));
    CHECK(run.after.timing.residentCopyBytes - run.before.timing.residentCopyBytes == owners[0]->size());
    CHECK(run.after.timing.uploadBytes[1] - run.before.timing.uploadBytes[1] == owners[0]->size());
    CHECK(run.Step("first owner again", { OwnedDraw(owners[0], { 0.2F, 0.6F, 0.9F, 1 }) }) == pictures[0]);
    CHECK((misses() == 0 && hits() == 1));
    CHECK(run.after.timing.residentBytesAvoided - run.before.timing.residentBytesAvoided == owners[0]->size());
    CHECK(run.after.timing.uploadBytes[1] == run.before.timing.uploadBytes[1]);

    UNSCOPED_INFO("a buffer that moved to new storage is not served from the chunk: the draw shows the new bytes");
    {
        auto changed = std::make_shared<std::vector<std::uint8_t>>(*QuadVertices(-0.9F, 1));
        changed->resize(256);
        const std::shared_ptr<const std::vector<std::uint8_t>> shared = changed;
        const auto                                             before = run.Step("a buffer before it changes", { OwnedDraw(shared, { 0.2F, 0.6F, 0.9F, 1 }) });
        CHECK(misses() == 1);
        std::vector<std::uint8_t> moved(*QuadVertices(-0.2F, 1));
        moved.resize(256);
        *changed         = std::move(moved);
        const auto after = run.Step("a buffer after it changed", { OwnedDraw(shared, { 0.2F, 0.6F, 0.9F, 1 }) });
        CHECK(after != before);
        CHECK(hits() == 0);
        const auto mutated = static_cast<std::size_t>(vertex_residency::Reason::Mutated);
        CHECK(run.after.timing.residentFallbackReasons[mutated] == run.before.timing.residentFallbackReasons[mutated] + 1);
    }

    UNSCOPED_INFO("a table with every chunk full gives up a chunk, and what it held is written again when drawn");
    for (std::size_t index = 1; index < 9; ++index)
        pictures.push_back(show("fill the chunks", index));
    CHECK(run.after.residentEvictions >= 1);
    for (std::size_t index = 0; index < 9; ++index)
        CHECK(show("every owner again", index) == pictures[index]);
    CHECK(run.after.residentEntries <= 8);
    CHECK(!rig.executor->Lost());
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

TEST_CASE("native_plume_executor_residency_batch_split_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    RawRenderer raw;
    // A ring of 48 KiB takes two 16 KiB textures and the constants of a draw at a time, so a frame
    // of draws that each sample a new texture splits again and again, and the ring wraps.
    NativePlumeExecutorOptions options;
    options.resources.uploadBytes = 48 * 1024;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    rig.executor->SetTiming(true);
    ResidencyRun run{ rig, raw };

    std::vector<NativeDrawReplayTexture>                          textures;
    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> owners;
    for (std::size_t index = 0; index < 8; ++index)
    {
        textures.push_back(VersionedTexture(std::uint8_t(index + 1), 64));
        owners.push_back(QuadVertices(-1.0F + 0.2F * float(index), 1.0F - 0.05F * float(index)));
    }
    // Every draw has the same constants, which a draw in the same list binds again and a draw in a
    // later list must not: the range the earlier list used may be reused by then, and the shader
    // shows the vertex, pixel and shared constants it reads.
    const auto frame = [&]
    {
        std::vector<NativeDrawReplayRecipe> draws;
        for (const std::size_t index : { 0, 1, 2, 3, 4, 5, 6, 7, 0, 3, 7 })
            draws.push_back(ConstantDraw(owners[index], textures[index]));
        return draws;
    };
    const auto first = run.Step("a frame that splits, first sight", frame());
    CHECK(run.after.batchSplits >= run.before.batchSplits + 2);
    CHECK(run.after.timing.residentMisses - run.before.timing.residentMisses == 8);
    CHECK(run.after.timing.residentHits - run.before.timing.residentHits == 3);
    CHECK(run.after.versionTextureUploads - run.before.versionTextureUploads == 8);

    UNSCOPED_INFO("the same frame again: no texture is uploaded, every vertex span is bound in place, and the picture is the same");
    CHECK(run.Step("a frame that splits, resident", frame()) == first);
    CHECK(run.after.textureUploads == run.before.textureUploads);
    CHECK(run.after.timing.residentHits - run.before.timing.residentHits == 11);
    CHECK(run.after.timing.residentMisses == run.before.timing.residentMisses);
    CHECK(run.after.timing.constantRepeatPreviousBytes[1] > run.before.timing.constantRepeatPreviousBytes[1]);
    CHECK(!rig.executor->Lost());
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

namespace
{

// A draw whose indices are the immutable shared payload `indices`.
NativeDrawReplayRecipe SharedIndexDraw(const std::shared_ptr<const std::vector<std::uint8_t>>& vertices, std::shared_ptr<const NativeDrawReplayIndices> indices, std::array<float, 4> color)
{
    auto draw = OwnedDraw(vertices, color);
    draw.indices.clear();
    draw.indexCount    = static_cast<std::uint32_t>(indices->Values().size());
    draw.sharedIndices = std::move(indices);
    return draw;
}

} // namespace

TEST_CASE("native_plume_executor_index_residency_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    RawRenderer raw;
    // Two chunks of 512 bytes hold four 256-byte spans: a fifth payload needs a chunk to go.
    NativePlumeExecutorOptions options;
    options.indexResidencyLimits.chunkBytes = 512;
    options.indexResidencyLimits.chunkCount = 2;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    rig.executor->SetTiming(true);
    ResidencyRun run{ rig, raw };

    const std::array<float, 4> color{ 0.2F, 0.6F, 0.9F, 1 };
    const auto                 quad    = QuadVertices(-1, 1);
    const auto                 words   = OwnedDraw(quad, color).indices;
    const std::uint64_t        bytes   = words.size() * sizeof(std::uint32_t);
    const auto                 payload = [&]
    {
        return std::make_shared<const NativeDrawReplayIndices>(words);
    };
    const auto hits = [&]
    {
        return run.after.timing.residentIndexHits - run.before.timing.residentIndexHits;
    };
    const auto misses = [&]
    {
        return run.after.timing.residentIndexMisses - run.before.timing.residentIndexMisses;
    };
    const auto ownerFallbacks = [&]
    {
        const auto owner = static_cast<std::size_t>(vertex_residency::Reason::Owner);
        return run.after.timing.residentIndexFallbackReasons[owner] - run.before.timing.residentIndexFallbackReasons[owner];
    };
    // The index_buffer entry of the bind kinds.
    constexpr std::size_t kIndexBind = 8;
    const auto            skips      = [&]
    {
        return run.after.timing.bindSkips[kIndexBind] - run.before.timing.bindSkips[kIndexBind];
    };

    const auto first = payload();
    UNSCOPED_INFO("a payload the table has not seen is written into a chunk, and its bytes are counted once");
    const auto picture = run.Step("first payload", { SharedIndexDraw(quad, first, color) });
    CHECK((misses() == 1 && hits() == 0));
    CHECK(run.after.timing.residentIndexCopyBytes - run.before.timing.residentIndexCopyBytes == bytes);
    CHECK(run.after.timing.uploadBytes[2] - run.before.timing.uploadBytes[2] == bytes);

    UNSCOPED_INFO("the same payload again is bound where it lives: no ring bytes, the same picture");
    CHECK(run.Step("first payload again", { SharedIndexDraw(quad, first, color) }) == picture);
    CHECK((hits() == 1 && misses() == 0));
    CHECK(run.after.timing.residentIndexBytesAvoided - run.before.timing.residentIndexBytesAvoided == bytes);
    CHECK(run.after.timing.uploadBytes[2] == run.before.timing.uploadBytes[2]);

    UNSCOPED_INFO("two draws of the same resident span in one list bind it once");
    CHECK(run.Step("two draws", { SharedIndexDraw(quad, first, color), SharedIndexDraw(quad, first, color) }) == picture);
    CHECK((hits() == 2 && misses() == 0));
    CHECK(skips() >= 1);

    UNSCOPED_INFO("equal words under another payload are written again, never served from the first");
    CHECK(run.Step("equal words, another payload", { SharedIndexDraw(quad, payload(), color) }) == picture);
    CHECK((misses() == 1 && hits() == 0));

    UNSCOPED_INFO("a draw with its own indices uses the ring and counts as an owner fallback");
    CHECK(run.Step("unshared indices", { OwnedDraw(quad, color) }) == picture);
    CHECK((hits() == 0 && misses() == 0 && ownerFallbacks() == 1));

    UNSCOPED_INFO("a table with every chunk full gives up a chunk, and what it held is written again when drawn");
    std::vector<std::shared_ptr<const NativeDrawReplayIndices>> payloads;
    for (std::size_t index = 0; index < 6; ++index)
    {
        payloads.push_back(payload());
        CHECK(run.Step("fill the chunks", { SharedIndexDraw(quad, payloads.back(), color) }) == picture);
    }
    CHECK(run.after.residentIndexEvictions >= 1);
    CHECK(run.after.residentIndexEntries <= 4);
    for (const auto& again : payloads)
        CHECK(run.Step("every payload again", { SharedIndexDraw(quad, again, color) }) == picture);
    CHECK(!rig.executor->Lost());
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

namespace
{

// Both residency cvars as they stood, put back when the case ends.
struct ResidencyCvars
{
    bool residency = REXCVAR_GET(native_vertex_residency);
    bool exact     = REXCVAR_GET(native_vertex_residency_exact);

    ~ResidencyCvars()
    {
        REXCVAR_SET(native_vertex_residency, residency);
        REXCVAR_SET(native_vertex_residency_exact, exact);
    }
};

} // namespace

TEST_CASE("native_plume_executor_vertex_residency_options_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    const ResidencyCvars saved;
    // The owner is rewritten in place, so its storage, size and capacity stay what they were.
    const auto changeInPlace = [](const std::shared_ptr<std::vector<std::uint8_t>>& owner)
    {
        const auto bytes = QuadVertices(-0.2F, 1);
        REQUIRE(bytes->size() == owner->size());
        std::memcpy(owner->data(), bytes->data(), bytes->size());
    };
    const auto ownerOf = [](float left)
    {
        return std::make_shared<std::vector<std::uint8_t>>(*QuadVertices(left, 1));
    };

    {
        UNSCOPED_INFO("exact mode: a span rewritten in place is not served from the chunk, as in the raw renderer");
        REXCVAR_SET(native_vertex_residency, true);
        REXCVAR_SET(native_vertex_residency_exact, true);
        RawRenderer                raw;
        NativePlumeExecutorOptions options;
        options.vertexResidencyExact = true;
        Rig rig;
        if (!rig.Open(options))
            SKIP("no D3D12 device is present");
        rig.executor->SetTiming(true);
        ResidencyRun run{ rig, raw };
        const auto   owner  = ownerOf(-0.9F);
        const auto   shared = std::shared_ptr<const std::vector<std::uint8_t>>(owner);
        const auto   show   = [&](const char* name)
        {
            return run.Step(name, { OwnedDraw(shared, { 0.2F, 0.6F, 0.9F, 1 }) });
        };
        const auto before = show("before the change");
        CHECK(run.after.timing.residentMisses == run.before.timing.residentMisses + 1);
        CHECK(show("unchanged") == before);
        CHECK(run.after.timing.residentHits == run.before.timing.residentHits + 1);
        changeInPlace(owner);
        const auto after = show("after the change in place");
        CHECK(after != before);
        CHECK(run.after.timing.residentHits == run.before.timing.residentHits);
        const auto mutated = static_cast<std::size_t>(vertex_residency::Reason::Mutated);
        CHECK(run.after.timing.residentFallbackReasons[mutated] == run.before.timing.residentFallbackReasons[mutated] + 1);
        CHECK(!rig.executor->Lost());
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }

    {
        UNSCOPED_INFO("residency off: no span is resident, and a rewritten buffer shows its new bytes");
        REXCVAR_SET(native_vertex_residency, false);
        REXCVAR_SET(native_vertex_residency_exact, false);
        RawRenderer                raw;
        NativePlumeExecutorOptions options;
        options.vertexResidency = false;
        Rig rig;
        REQUIRE(rig.Open(options));
        rig.executor->SetTiming(true);
        ResidencyRun run{ rig, raw };
        const auto   owner  = ownerOf(-0.9F);
        const auto   shared = std::shared_ptr<const std::vector<std::uint8_t>>(owner);
        const auto   show   = [&](const char* name)
        {
            return run.Step(name, { OwnedDraw(shared, { 0.2F, 0.6F, 0.9F, 1 }) });
        };
        const auto before = show("before the change");
        CHECK(show("unchanged") == before);
        changeInPlace(owner);
        CHECK(show("after the change in place") != before);
        CHECK((run.after.timing.residentHits == 0 && run.after.timing.residentMisses == 0));
        CHECK(run.after.residentEntries == 0);
        CHECK(!rig.executor->Lost());
        CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }
}

namespace
{

// Shaders that keep a list on the GPU for a while: a long dependent loop whose result is the plain
// value, so that the picture is still the texel or the vertex coordinate.
const std::vector<std::uint8_t>& HeavySampleShader()
{
    static const auto bytes = Compile("Texture2D<float4> t : register(t0, space0);\n"
                                      "SamplerState s : register(s0, space3);\n"
                                      "cbuffer Pixel : register(b1, space4) { float4 color; };\n"
                                      "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { float4 c = t.SampleLevel(s, uv, 0); float a = 0; [loop] for (int i = 0; i < 65536; ++i) a = a * 0.5 + c.x * 0.5; return float4(a, c.y, c.z, c.w) * color; }",
                                      "ps_5_1");
    return bytes;
}

const std::vector<std::uint8_t>& HeavyFlatShader()
{
    static const auto bytes = Compile("cbuffer Pixel : register(b1, space4) { float4 color; };\n"
                                      "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { float a = 0; [loop] for (int i = 0; i < 65536; ++i) a = a * 0.5 + uv.x * 0.5; return color * (a + 0.25); }",
                                      "ps_5_1");
    return bytes;
}

// A draw from OwnedDraw that runs the heavy shader, repeated so that the list outlasts the recording.
std::vector<NativeDrawReplayRecipe> Heavy(NativeDrawReplayRecipe draw)
{
    draw.pixelShaderDxil = draw.textureMask ? HeavySampleShader() : HeavyFlatShader();
    draw.pixelShaderHash = draw.textureMask ? 24 : 25;
    return std::vector<NativeDrawReplayRecipe>(4, draw);
}

// A script of frames run twice: first through the raw executor, to take its pictures, and then
// through the Plume executor with nothing waited for between the frames, each returning its output
// with its completion. The pictures must match.
struct FlightRun
{
    Rig&         rig;
    RawRenderer& raw;
    bool         plume = false;
    // The Plume pass requires that the frame before is still running when the next is recorded.
    bool requireOverlap = false;
    // The Plume pass also requires that the frame before is still running when the next one's Execute returns.
    bool                                                                 holdThrough = false;
    std::uint64_t                                                        last        = 0;
    std::vector<std::vector<std::uint32_t>>                              expected;
    std::vector<std::shared_ptr<std::optional<NativePlumeFrameOutcome>>> outcomes;

    // `after` runs when the frame completes: at once for the raw executor, which finished it, and
    // from the retire of the Plume executor, whenever that comes.
    void Submit(const char* name, std::vector<NativeDrawReplayRecipe> draws, std::function<void()> after = {})
    {
        auto frame = dof::frameOf(std::move(draws));
        if (!plume)
        {
            expected.push_back(raw.Words(std::move(frame), dof::kSize, dof::kSize));
            if (after)
                after();
            return;
        }
        const auto before = last;
        if (requireOverlap && last)
        {
            UNSCOPED_INFO(name << ": the frame before must still be on the GPU when this one is recorded");
            REQUIRE(rig.executor->PlumeTimeline().Completed() < last);
        }
        const auto outcome = outcomes.emplace_back(std::make_shared<std::optional<NativePlumeFrameOutcome>>());
        const auto submit  = rig.executor->Execute(std::move(frame), [outcome, after](const NativePlumeFrameOutcome& done)
                                                   {
                                                      *outcome = done;
                                                      if (after)
                                                          after();
                                                   });
        INFO(name << ": " << submit.error);
        REQUIRE(submit.submitted);
        if (holdThrough && before)
        {
            // Read after Execute returns, so what it evicted or reused was done while the frame before was
            // still running: a value that is incomplete now was incomplete throughout.
            UNSCOPED_INFO(name << ": the frame before must still have been on the GPU while this one was recorded");
            REQUIRE(rig.executor->PlumeTimeline().Completed() < before);
        }
        last = submit.value;
    }

    void Run(const char* name, const std::function<void(FlightRun&)>& script)
    {
        script(*this);
        plume = true;
        script(*this);
        REQUIRE(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(60)));
        REQUIRE(outcomes.size() == expected.size());
        for (std::size_t index = 0; index < outcomes.size(); ++index)
        {
            REQUIRE(outcomes[index]->has_value());
            const auto& done = **outcomes[index];
            REQUIRE((done.success && done.rawRowPitch == dof::kSize * 4 && done.rawOutput.size() == std::size_t(dof::kSize) * dof::kSize * 4));
            std::vector<std::uint32_t> words(std::size_t(dof::kSize) * dof::kSize);
            std::memcpy(words.data(), done.rawOutput.data(), done.rawOutput.size());
            std::string first;
            const auto  count = Mismatches(expected[index], words, first, dof::kSize);
            UNSCOPED_INFO(std::format("{}: frame {} differs from the raw executor in {} words{}", name, index, count, first));
            CHECK(count == 0);
        }
    }
};

} // namespace

TEST_CASE("native_plume_executor_residency_in_flight_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    RawRenderer raw;
    const auto  area   = QuadVertices(-1, 1);
    const auto  errors = rerevved::tests::plume_debug::Errors().load();

    {
        UNSCOPED_INFO("a texture the store drops while a list that samples it is still running is not rewritten under that list");
        NativePlumeExecutorOptions options;
        Rig                        rig;
        if (!rig.Open(options))
            SKIP("no D3D12 device is present");
        FlightRun run{ rig, raw };
        run.requireOverlap = true;
        run.holdThrough    = true;
        // Each frame samples a version of its own, which expires with the frame, so the store drops its texture
        // at a later frame while lists that sampled it may still run.
        run.Run("texture eviction in flight", [&](FlightRun& frames)
                {
                    for (std::size_t round = 0; round < 12; ++round)
                    {
                        const auto version = VersionedTexture(static_cast<std::uint8_t>(4 + round));
                        frames.Submit("a version that expires", Heavy(OwnedDraw(area, { 0.5F, 0.7F, 0.9F, 1 }, &version)));
                    }
                });
        CHECK(rig.executor->Stats().versionTextureEvictions >= 1);
        UNSCOPED_INFO("with the debug layer on, nothing was released while a list still used it");
        CHECK(rerevved::tests::plume_debug::Errors().load() == errors);
    }

    {
        UNSCOPED_INFO("a chunk the table reuses, and a buffer it unlinks, while lists that read them are still running");
        NativePlumeExecutorOptions options;
        options.vertexResidencyLimits.chunkBytes = 1024;
        options.vertexResidencyLimits.chunkCount = 2;
        Rig rig;
        REQUIRE(rig.Open(options));
        FlightRun run{ rig, raw };
        run.requireOverlap = true;
        run.holdThrough    = true;
        run.Run("vertex chunk reuse in flight", [&](FlightRun& frames)
                {
                    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> owners;
                    for (std::size_t index = 0; index < 9; ++index)
                        owners.push_back(QuadVertices(-1.0F + 0.15F * float(index), 1));
                    auto changing = std::make_shared<std::vector<std::uint8_t>>(*QuadVertices(-0.5F, 1));
                    for (std::size_t round = 0; round < 3; ++round)
                    {
                        for (std::size_t index = 0; index < owners.size(); ++index)
                            frames.Submit("an owner in rotation", Heavy(OwnedDraw(owners[index], { 0.2F, 0.6F, 0.9F, 1 })));
                        // The buffer moves into new storage between two lists that draw it.
                        const std::shared_ptr<const std::vector<std::uint8_t>> shared = changing;
                        frames.Submit("a buffer before it moves", Heavy(OwnedDraw(shared, { 0.2F, 0.6F, 0.9F, 1 })));
                        std::vector<std::uint8_t> moved(*QuadVertices(-0.1F * float(round + 1), 1));
                        moved.resize(changing->size() + 256 * (round + 1));
                        *changing                                                    = std::move(moved);
                        const std::shared_ptr<const std::vector<std::uint8_t>> grown = changing;
                        frames.Submit("a buffer after it moved", Heavy(OwnedDraw(grown, { 0.2F, 0.6F, 0.9F, 1 })));
                    }
                });
        CHECK(rig.executor->Stats().residentEvictions >= 1);
        CHECK(rerevved::tests::plume_debug::Errors().load() == errors);
    }
}

namespace
{

// A draw whose indices alone pass half of a 64 KiB ring.
NativeDrawReplayRecipe BigIndexDraw(std::shared_ptr<const std::vector<std::uint8_t>> vertices, std::array<float, 4> color)
{
    auto draw = OwnedDraw(std::move(vertices), color);
    draw.indices.clear();
    for (std::size_t quad = 0; quad < 1500; ++quad)
        draw.indices.insert(draw.indices.end(), { 0, 1, 2, 0, 2, 3 });
    draw.indexCount = static_cast<std::uint32_t>(draw.indices.size());
    return draw;
}

// Draws of the heavy shader with a color each, so that no constant block repeats and the ring fills.
std::vector<NativeDrawReplayRecipe> HeavyDistinct(const std::shared_ptr<const std::vector<std::uint8_t>>& vertices)
{
    std::vector<NativeDrawReplayRecipe> draws;
    for (std::size_t index = 0; index < 4; ++index)
    {
        auto draw            = OwnedDraw(vertices, { 0.1F + 0.2F * float(index), 0.5F, 0.3F, 1 });
        draw.pixelShaderDxil = HeavyFlatShader();
        draw.pixelShaderHash = 25;
        SetFloats(draw.vertexConstants, 0.001F * float(index), 0, 0, 0);
        SetFloats(draw.sharedConstants, float(index), 0, 0, 0);
        draws.push_back(std::move(draw));
    }
    return draws;
}

} // namespace

TEST_CASE("native_plume_executor_resident_draw_ring_gpu", "[ctest][native-plume-executor][native_gpu][timeout-120]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    RawRenderer raw;
    // Each of these draws needs 44 KiB of a 64 KiB ring, so every one ends the list before it.
    NativePlumeExecutorOptions options;
    options.resources.uploadBytes = 64 * 1024;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    rig.executor->SetTiming(true);
    ResidencyRun                                                  run{ rig, raw };
    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> owners{ QuadVertices(-1.0F, 1), QuadVertices(-0.4F, 1) };
    const auto                                                    frame = [&]
    {
        std::vector<NativeDrawReplayRecipe> draws;
        for (const std::size_t index : { 0, 1, 0, 1, 0 })
            draws.push_back(BigIndexDraw(owners[index], { 0.2F + 0.1F * float(draws.size()), 0.6F, 0.9F, 1 }));
        return draws;
    };
    const auto first = run.Step("resident draws with indices over half the ring", frame());
    CHECK(run.after.batchSplits >= run.before.batchSplits + 4);
    CHECK(run.after.timing.residentMisses - run.before.timing.residentMisses == 2);
    CHECK(run.after.timing.residentHits - run.before.timing.residentHits == 3);
    CHECK(run.Step("the same frame, resident", frame()) == first);
    CHECK(run.after.timing.residentHits - run.before.timing.residentHits == 5);
    CHECK(!rig.executor->Lost());
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

TEST_CASE("native_plume_executor_resident_span_over_ring_gpu", "[ctest][native-plume-executor][native_gpu][timeout-120]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    RawRenderer raw;
    // The vertex span (40 KiB) and the indices (36 KiB) together pass the 64 KiB ring, but the span
    // lives in a resident chunk, so the draw takes only its constants and indices from the ring, as
    // it does from raw's.
    NativePlumeExecutorOptions options;
    options.resources.uploadBytes = 64 * 1024;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    rig.executor->SetTiming(true);
    ResidencyRun run{ rig, raw };
    auto         bytes = std::make_shared<std::vector<std::uint8_t>>(*QuadVertices(-1.0F, 1));
    bytes->resize(40 * 1024);
    const std::shared_ptr<const std::vector<std::uint8_t>> owner = bytes;
    const auto                                             first = run.Step("a draw whose resident span passes the ring with its indices", { BigIndexDraw(owner, { 0.2F, 0.6F, 0.9F, 1 }) });
    CHECK(run.after.timing.residentMisses - run.before.timing.residentMisses == 1);
    CHECK(run.Step("the same draw, resident", { BigIndexDraw(owner, { 0.2F, 0.6F, 0.9F, 1 }) }) == first);
    CHECK(run.after.timing.residentHits - run.before.timing.residentHits == 1);
    CHECK(!rig.executor->Lost());
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

TEST_CASE("native_plume_executor_exact_owner_rewritten_in_wait_gpu", "[ctest][native-plume-executor][native_gpu][timeout-120]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    const ResidencyCvars saved;
    REXCVAR_SET(native_vertex_residency, true);
    REXCVAR_SET(native_vertex_residency_exact, true);
    RawRenderer                raw;
    NativePlumeExecutorOptions options;
    options.vertexResidencyExact  = true;
    options.resources.uploadBytes = 64 * 1024;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    FlightRun run{ rig, raw };
    run.requireOverlap = true;
    // The rewrite must run in the blocking wait for ring room, which counts itself before it blocks, and not
    // in the retirement at the start of Execute: the count is read from the completion that rewrites.
    std::uint64_t                waitsBeforeSecond = 0;
    std::optional<std::uint64_t> waitsAtRewrite;
    // A frame's completion rewrites the owner in place, from A to B, while the next frame is
    // waiting for ring space in the middle of the draw that first sees the owner. The frame after
    // restores A: a table that kept A's snapshot with B's bytes would serve B for it.
    run.Run("an owner rewritten while a draw waits", [&](FlightRun& frames)
            {
                const auto owner  = std::make_shared<std::vector<std::uint8_t>>(*QuadVertices(-0.9F, 1));
                const auto shared = std::shared_ptr<const std::vector<std::uint8_t>>(owner);
                const auto other  = QuadVertices(-0.3F, 1);
                const auto setTo  = [owner](float left)
                {
                    const auto bytes = QuadVertices(left, 1);
                    std::memcpy(owner->data(), bytes->data(), bytes->size());
                };
                frames.Submit("heavy, and it rewrites the owner when it completes", HeavyDistinct(other), [setTo, &run, &rig, &waitsAtRewrite]
                              {
                                  setTo(-0.2F);
                                  if (run.plume && !waitsAtRewrite)
                                      waitsAtRewrite = rig.executor->Stats().roomWaits;
                              });
                if (frames.plume)
                    waitsBeforeSecond = rig.executor->Stats().roomWaits;
                frames.Submit("the owner, first seen while the ring is full", { BigIndexDraw(shared, { 0.2F, 0.6F, 0.9F, 1 }) });
                setTo(-0.9F);
                frames.Submit("the owner restored", { BigIndexDraw(shared, { 0.2F, 0.6F, 0.9F, 1 }) });
                frames.Submit("the owner again", { BigIndexDraw(shared, { 0.2F, 0.6F, 0.9F, 1 }) });
            });
    UNSCOPED_INFO("the completion ran in the draw's wait for ring room");
    REQUIRE(waitsAtRewrite.has_value());
    CHECK(*waitsAtRewrite == waitsBeforeSecond + 1);
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_prefix_large_texture_gpu", "[ctest][native-plume-executor][native_gpu][timeout-300]")
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    RawRenderer raw;
    // A 256 KiB texture does not fit a 64 KiB ring, so its upload buffer is one of its own.
    NativePlumeExecutorOptions options;
    options.resources.uploadBytes = 64 * 1024;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    rig.executor->SetTiming(true);
    const auto big = VersionedTexture(7, 256);

    // The packet clears and draws the texture; the terminal resumes the pass and draws it again.
    auto packet = dof::frameOf({ OwnedDraw(QuadVertices(-1, 0.2F), { 1, 1, 1, 1 }, &big) });
    packet.textures.clear();
    packet.passes[0].resolves.clear();
    packet.outputTextureId = 0;
    packet.retainOnly = packet.returnRawOutput = false;
    packet.identityAttachments                 = true;
    packet.passes[0].presented                 = true;
    packet.passes[0].target                    = { dof::kSize, dof::kSize, 1, NativeDrawReplayTargetFormat::Rgba8, 0 };
    packet.passes[0].clears[0].depth = packet.passes[0].clears[0].stencil = false;
    // An off-screen pass in between, so that the terminal's presented pass resumes the first.
    NativeRenderFrame side;
    side.identityAttachments = true;
    {
        NativeRenderFramePass pass;
        pass.target = { 32, dof::kSize, 1, NativeDrawReplayTargetFormat::Rgba8, 0x100 };
        NativeRenderFramePass::Clear clear;
        clear.rectangle = { 0, 0, 32, std::int32_t(dof::kSize) };
        clear.color     = true;
        pass.clears.push_back(clear);
        side.passes.push_back(std::move(pass));
    }
    auto tail = dof::frameOf({ OwnedDraw(QuadVertices(-0.2F, 1), { 1, 1, 1, 1 }, &big) });
    tail.passes[0].clears.clear();
    tail.passes[0].resumeAttachments = true;
    tail.passes[0].presented         = true;
    tail.passes[0].target            = packet.passes[0].target;
    tail.continuedPrefixPasses       = 2;
    tail.identityAttachments         = true;

    std::vector<std::uint32_t> expected;
    {
        std::string error;
        REQUIRE(raw.renderer.RecordRenderFramePrefix(packet, error));
        INFO("raw side packet: " << error);
        REQUIRE(raw.renderer.AppendRenderFramePasses(side, error));
        INFO("raw terminal");
        const auto result = raw.renderer.SubmitRenderFrame(tail);
        INFO(result.error);
        REQUIRE((result.success && result.rawRowPitch == dof::kSize * 4));
        expected.resize(std::size_t(dof::kSize) * dof::kSize);
        std::memcpy(expected.data(), result.rawOutput.data(), result.rawOutput.size());
    }
    const auto desc = FrameDesc(rig, tail.textures[0]);
    rig.Forget(desc);
    const auto created = rig.executor->Stats().timing.uploadBuffersCreated;
    // Nothing is waited for between the packet and the terminal.
    const auto prefix = rig.executor->ExecutePrefix(packet, {});
    INFO("plume prefix: " << prefix.error);
    REQUIRE(prefix.submitted);
    UNSCOPED_INFO("the packet's list is not retired yet, and it holds the upload buffer its copy reads");
    CHECK(rig.executor->HeldUploadBuffers() == 1);
    const auto sidePrefix = rig.executor->ExecutePrefix(side, {});
    INFO("plume side packet: " << sidePrefix.error);
    REQUIRE(sidePrefix.submitted);
    const auto before = rig.executor->Stats();
    const auto submit = rig.executor->Execute(Stripped(tail), [](const NativePlumeFrameOutcome& outcome)
                                              {
                                                  CHECK(outcome.success);
                                              });
    INFO("plume terminal: " << submit.error);
    REQUIRE(submit.submitted);
    CheckSlotsHold("terminal after a large prefix texture", expected, rig.ReadMany(desc, 1), dof::kSize);
    const auto after = rig.executor->Stats();
    CHECK(after.timing.uploadBuffersCreated == created + 1);
    CHECK(after.versionTextureHits == before.versionTextureHits + 1);
    CHECK(!rig.executor->Lost());
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
}

TEST_CASE("native_plume_executor_pipeline_log_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    // With the log on, a pipeline the stream builds before a precache attaches reaches the
    // precache's recording as if it had been attached from the first frame.
    Rig                        rig;
    NativePlumeExecutorOptions options;
    options.pipelineLog = true;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    const auto collect = [](const NativePlumeFrameOutcome&)
    {
    };
    const auto early      = Quad({}, 1, 0, 0);
    auto       later      = Quad({}, 0, 1, 0);
    later.blend.writeMask = 0x7;
    REQUIRE(rig.executor->Execute(Checked({ DrawPass({ early }) }), collect).submitted);

    NativePipelineKeyFileIdentity identity;
    REQUIRE(NativePipelineKeyFileIdentityOf(std::string(64, 'a'), identity));
    NativePipelinePrecacheOptions precacheOptions;
    precacheOptions.record = true;
    const auto precache    = std::make_shared<NativePipelinePrecache>(precacheOptions, NativePipelineShaderIndex{}, identity, std::vector<NativePipelineKeyEntry>{}, std::vector<NativePipelineKeyEntry>{});
    rig.executor->AttachPipelinePrecache(precache);
    REQUIRE(rig.executor->Execute(Checked({ DrawPass({ early, later }) }), collect).submitted);
    REQUIRE(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));

    UNSCOPED_INFO("both pipelines are recorded, the one built before the attach first, as the stream keyed them");
    const auto recorded = precache->RecordedEntries();
    REQUIRE(recorded.size() == 2);
    for (std::size_t at = 0; at < recorded.size(); ++at)
    {
        CAPTURE(at);
        NativePipelineKeyEntry expected;
        REQUIRE(NativePipelineKeyEntryOf(at == 0 ? early : later, NativePipelineShaderIndex{}, plume::RenderShaderFormat::DXIL, expected));
        CHECK(recorded[at].lookupState == expected.lookupState);
        CHECK(recorded[at].descState == expected.descState);
        CHECK(recorded[at].vertexBytes == expected.vertexBytes);
        CHECK(recorded[at].pixelBytes == expected.pixelBytes);
        CHECK(recorded[at].depthOnly == expected.depthOnly);
    }
    CHECK(precache->Stats().unknown == 1);
}

TEST_CASE("native_plume_executor_pipeline_key_gpu", "[ctest][native-plume-executor][native_gpu][timeout-180]")
{
    // Pins what a key file records, as the executor's own draw path hands it to the
    // resources: the lookup key and the description of a fixed draw. The shaders are compiled
    // here, so their bytes are checked for place and identity and pinned through fixed stand-ins.
    // A change here changes what a key file means: bump kNativePipelineKeyLayoutVersion.
    struct Spy final : NativePlumePipelineSource
    {
        std::vector<std::vector<std::uint8_t>> taken, built, vertexShaders, pixelShaders;
        // The shader spans point into the frame, so only their copies outlive the call.
        std::vector<NativeGraphicsPipelineDesc> descs;

        bool Take(std::span<const std::uint8_t> key, NativePlumePrecachedPipeline&) override
        {
            taken.emplace_back(key.begin(), key.end());
            return false;
        }

        void Built(std::span<const std::uint8_t> key, const NativeGraphicsPipelineDesc& desc, std::uint64_t) override
        {
            built.emplace_back(key.begin(), key.end());
            vertexShaders.emplace_back(desc.vertexShader.begin(), desc.vertexShader.end());
            pixelShaders.emplace_back(desc.pixelShader.begin(), desc.pixelShader.end());
            descs.push_back(desc);
            descs.back().vertexShader = {};
            descs.back().pixelShader  = {};
        }

        void Mismatched(std::span<const std::uint8_t>) override
        {
        }
    };

    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    Spy spy;
    rig.executor->Resources().SetPipelineSource(&spy);
    const auto collect = [](const NativePlumeFrameOutcome&)
    {
    };
    auto draw          = Quad({}, 1, 0, 0);
    draw.depth.enabled = draw.depth.writeEnabled = true;
    draw.depth.compare                           = 4;
    REQUIRE(rig.executor->Execute(Checked({ DrawPass({ draw }) }), collect).submitted);
    REQUIRE(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    rig.executor->Resources().SetPipelineSource(nullptr);
    REQUIRE(spy.taken.size() == 1);
    REQUIRE(spy.built.size() == 1);
    CHECK(spy.taken[0] == spy.built[0]);
    const auto& key  = spy.built[0];
    const auto& desc = spy.descs[0];
    const auto  fnv  = [](std::span<const std::uint8_t> bytes)
    {
        std::uint64_t hash = 14695981039346656037ULL;
        for (const auto byte : bytes)
            hash = (hash ^ byte) * 1099511628211ULL;
        return std::format("{:016X}/{}", hash, bytes.size());
    };

    UNSCOPED_INFO("the key is the vertex run and the pixel run, each after its u64 size, then the state");
    std::span<const std::uint8_t> vertex, pixel, state;
    REQUIRE(SplitNativePipelineLookupKey(key, vertex, pixel, state));
    CHECK(std::ranges::equal(vertex, VertexShader()));
    CHECK(std::ranges::equal(pixel, FlatShader()));
    CHECK(fnv(state) == "C9434EC48F2FBED8/55");

    UNSCOPED_INFO("the description is built from the draw's own shaders");
    CHECK(spy.vertexShaders[0] == VertexShader());
    CHECK(spy.pixelShaders[0] == FlatShader());
    std::vector<std::uint8_t> descState;
    AppendNativePipelineDescState(descState, desc);
    CHECK(fnv(descState) == "6C921E455F5ABFF9/101");
    auto                              standIn = desc;
    const std::array<std::uint8_t, 8> fakeVertex{ 1, 2, 3, 4, 5, 6, 7, 8 };
    const std::array<std::uint8_t, 4> fakePixel{ 9, 10, 11, 12 };
    standIn.vertexShader = fakeVertex;
    standIn.pixelShader  = fakePixel;
    CHECK(fnv(NativePlumePipelineKey(standIn)) == "5511BB5241175187/228");

    UNSCOPED_INFO("the shared functions the offline generator uses give the same key and description");
    NativePipelineKeyEntry entry;
    REQUIRE(NativePipelineKeyEntryOf(draw, NativePipelineShaderIndex{}, RenderShaderFormat::DXIL, entry));
    CHECK(std::ranges::equal(state, entry.lookupState));
    CHECK(descState == entry.descState);
}
