// The DXIL helper passes of the Plume executor on a real D3D12 device through
// Plume, each against the raw executor's FXC build of the same HLSL. The
// reference is compiled at run time from the helper sources of
// native_renderer_d3d12.cpp, so a change to a raw helper that the DXIL copy does
// not follow fails here. Reference pipelines run through Plume on the same
// layout, which also shows that Plume's D3D12 backend takes FXC DXBC.

#include "gpu/plume/native_plume_formats.h"
#include "gpu/plume/native_plume_helpers.h"
#include "gpu/plume/native_plume_objects.h"

#include "native_plume_backend_probe.h"

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <plume_d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

using namespace rerevved::gpu;
using namespace plume;

namespace
{

constexpr std::uint32_t kSize = 64;

static_assert(NativePlumeHelperHasVariant(NativePlumeHelperPass::FrameResolve, true));
static_assert(NativePlumeHelperHasVariant(NativePlumeHelperPass::GuestWordDepth, true));
static_assert(!NativePlumeHelperHasVariant(NativePlumeHelperPass::Copy, true));
static_assert(!NativePlumeHelperHasVariant(NativePlumeHelperPass::Gamma, true));
static_assert(!NativePlumeHelperHasVariant(NativePlumeHelperPass::SurfaceDepth, true));
static_assert(NativePlumeHelperTextureCount(NativePlumeHelperPass::GuestWordDepth) == 2);
static_assert(NativePlumeHelperTextureCount(NativePlumeHelperPass::GuestWordColor) == 1);

std::string ReadFile(const char* path)
{
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

// The text of one helper source of the raw executor, between its raw string
// delimiters.
std::string RawSource(const char* name)
{
    static const std::string file = ReadFile(REREVVED_RAW_HELPER_SOURCE);
    REQUIRE_FALSE(file.empty());
    const std::string head  = std::string("constexpr const char* ") + name + " = R\"hlsl(";
    auto              begin = file.find(head);
    REQUIRE(begin != std::string::npos);
    begin += head.size();
    const auto end = file.find(")hlsl\"", begin);
    REQUIRE(end != std::string::npos);
    return file.substr(begin, end - begin);
}

// The raw executor's compile call, FXC at optimization level 3.
std::vector<std::uint8_t> Fxc(const std::string& source, const char* entry, const char* profile)
{
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const auto                       hr = D3DCompile(source.c_str(), source.size(), "native_draw_replay_helper", nullptr, nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
    REQUIRE(SUCCEEDED(hr));
    const auto* data = static_cast<const std::uint8_t*>(code->GetBufferPointer());
    return std::vector<std::uint8_t>(data, data + code->GetBufferSize());
}

// A device of no backend that counts shader creations; every other creation
// returns nothing.
class NoBackendDevice final : public RenderDevice
{
public:
    int shaders = 0;

    std::unique_ptr<RenderShader> createShader(const void*, uint64_t, const char*, RenderShaderFormat) override
    {
        ++shaders;
        return nullptr;
    }

    const RenderDeviceCapabilities& getCapabilities() const override
    {
        return capabilities;
    }

    const RenderDeviceDescription& getDescription() const override
    {
        return description;
    }

    std::unique_ptr<RenderDescriptorSet> createDescriptorSet(const RenderDescriptorSetDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderSampler> createSampler(const RenderSamplerDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderPipeline> createComputePipeline(const RenderComputePipelineDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderPipeline> createGraphicsPipeline(const RenderGraphicsPipelineDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderPipeline> createRaytracingPipeline(const RenderRaytracingPipelineDesc&, const RenderPipeline*) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderCommandQueue> createCommandQueue(RenderCommandListType) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderBuffer> createBuffer(const RenderBufferDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderTexture> createTexture(const RenderTextureDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderAccelerationStructure> createAccelerationStructure(const RenderAccelerationStructureDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderPool> createPool(const RenderPoolDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderPipelineLayout> createPipelineLayout(const RenderPipelineLayoutDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderCommandFence> createCommandFence() override
    {
        return nullptr;
    }

    std::unique_ptr<RenderCommandSemaphore> createCommandSemaphore() override
    {
        return nullptr;
    }

    std::unique_ptr<RenderFramebuffer> createFramebuffer(const RenderFramebufferDesc&) override
    {
        return nullptr;
    }

    std::unique_ptr<RenderQueryPool> createQueryPool(uint32_t) override
    {
        return nullptr;
    }

    void setBottomLevelASBuildInfo(RenderBottomLevelASBuildInfo&, const RenderBottomLevelASMesh*, uint32_t, bool, bool) override
    {
    }

    void setTopLevelASBuildInfo(RenderTopLevelASBuildInfo&, const RenderTopLevelASInstance*, uint32_t, bool, bool) override
    {
    }

    void setShaderBindingTableInfo(RenderShaderBindingTableInfo&, const RenderShaderBindingGroups&, const RenderPipeline*, RenderDescriptorSet**, uint32_t) override
    {
    }

    RenderSampleCounts getSampleCountsSupported(RenderFormat) const override
    {
        return 0;
    }

    bool beginCapture() override
    {
        return false;
    }

    bool endCapture() override
    {
        return false;
    }

private:
    RenderDeviceCapabilities capabilities;
    RenderDeviceDescription  description;
};

struct Rng
{
    std::uint32_t state = 0x1234567U;

    std::uint32_t Next()
    {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    }
};

std::vector<std::uint8_t> RandomWords(std::uint32_t seed)
{
    Rng rng;
    rng.state += seed * 7919U;
    std::vector<std::uint8_t> bytes(std::size_t(kSize) * kSize * 4);
    for (std::size_t offset = 0; offset < bytes.size(); offset += 4)
    {
        const auto word = rng.Next();
        std::memcpy(&bytes[offset], &word, 4);
    }
    return bytes;
}

std::size_t DistinctWords(const std::vector<std::uint8_t>& bytes)
{
    std::set<std::uint32_t> words;
    for (std::size_t offset = 0; offset + 4 <= bytes.size(); offset += 4)
    {
        std::uint32_t word;
        std::memcpy(&word, &bytes[offset], 4);
        words.insert(word);
    }
    return words.size();
}

std::uint32_t WordAt(const std::vector<std::uint8_t>& bytes, std::size_t index)
{
    std::uint32_t word;
    std::memcpy(&word, &bytes[index * 4], 4);
    return word;
}

struct FrameResolveConstants
{
    std::uint32_t sampleA = 0, sampleB = 0;
    float         valueScale  = 1.0F;
    std::uint32_t swapRedBlue = 0;
    std::int32_t  offsetX = 0, offsetY = 0;
    std::uint32_t roundUnorm8 = 0, fixed16 = 0;
};

struct GuestWordConstants
{
    std::uint32_t sampleA = 0, sampleB = 0, packing = 1, padding = 0;
    std::int32_t  offsetX = 0, offsetY = 0;
    std::uint32_t pad[2] = {};
};

struct Source
{
    RenderTexture*           texture = nullptr;
    const RenderTextureView* view    = nullptr;
};

struct Rig
{
    std::unique_ptr<RenderInterface>           iface;
    std::unique_ptr<RenderDevice>              device;
    std::unique_ptr<RenderCommandQueue>        queue;
    std::unique_ptr<RenderCommandList>         list;
    std::unique_ptr<RenderCommandFence>        fence;
    std::vector<std::unique_ptr<RenderShader>> shaders;

    void Open()
    {
        iface = CreateD3D12Interface();
        REQUIRE(iface);
        device = iface->createDevice();
        REQUIRE(device);
        queue = device->createCommandQueue(RenderCommandListType::DIRECT);
        REQUIRE(queue);
        list  = queue->createCommandList();
        fence = device->createCommandFence();
        REQUIRE(list);
        REQUIRE(fence);
    }

    void Submit(const std::function<void(RenderCommandList&)>& record)
    {
        list->begin();
        record(*list);
        list->end();
        queue->executeCommandLists(list.get(), fence.get());
        queue->waitForCommandFence(fence.get());
    }

    const RenderShader* Shader(const std::vector<std::uint8_t>& bytes)
    {
        auto shader = device->createShader(bytes.data(), bytes.size(), "main", RenderShaderFormat::DXIL);
        REQUIRE(shader);
        shaders.push_back(std::move(shader));
        return shaders.back().get();
    }

    std::unique_ptr<RenderTexture> Texture(NativeTextureFormat format, std::uint32_t usage, std::uint32_t samples = 1)
    {
        NativeTextureDesc desc;
        desc.width       = kSize;
        desc.height      = kSize;
        desc.format      = format;
        desc.usage       = static_cast<std::uint8_t>(usage);
        desc.sampleCount = samples;
        auto created     = CreateNativePlumeTexture(*device, desc);
        REQUIRE(created.object);
        return std::move(created.object);
    }

    // Fills a 64x64 four-byte-per-texel texture; rows are exactly 256 bytes.
    void Upload(RenderTexture& texture, NativeTextureFormat format, const std::vector<std::uint8_t>& bytes)
    {
        REQUIRE(bytes.size() == std::size_t(kSize) * kSize * 4);
        auto upload = device->createBuffer(RenderBufferDesc::UploadBuffer(bytes.size()));
        REQUIRE(upload);
        auto* mapped = static_cast<std::uint8_t*>(upload->map());
        REQUIRE(mapped);
        std::memcpy(mapped, bytes.data(), bytes.size());
        REQUIRE(upload->flushMappedRange());
        upload->unmap();
        Submit(
            [&](RenderCommandList& commands)
            {
                commands.barriers(RenderBarrierStage::COPY, RenderTextureBarrier(&texture, RenderTextureLayout::COPY_DEST));
                commands.copyTextureRegion(RenderTextureCopyLocation::Subresource(&texture), RenderTextureCopyLocation::PlacedFootprint(upload.get(), NativePlumeResourceFormat(format), kSize, kSize, 1, kSize), 0, 0, 0);
                commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(&texture, RenderTextureLayout::SHADER_READ));
            });
    }

    std::vector<std::uint8_t> Read(RenderTexture& texture, NativeTextureFormat format)
    {
        auto readback = device->createBuffer(RenderBufferDesc::ReadbackBuffer(std::uint64_t(kSize) * kSize * 4));
        REQUIRE(readback);
        Submit(
            [&](RenderCommandList& commands)
            {
                commands.barriers(RenderBarrierStage::COPY, RenderTextureBarrier(&texture, RenderTextureLayout::COPY_SOURCE));
                commands.copyTextureRegion(RenderTextureCopyLocation::PlacedFootprint(readback.get(), NativePlumeResourceFormat(format), kSize, kSize, 1, kSize), RenderTextureCopyLocation::Subresource(&texture), 0, 0, 0);
            });
        std::vector<std::uint8_t> bytes(std::size_t(kSize) * kSize * 4);
        const void*               mapped = readback->map();
        REQUIRE(mapped);
        REQUIRE(readback->invalidateMappedRange());
        std::memcpy(bytes.data(), mapped, bytes.size());
        readback->unmap();
        return bytes;
    }

    // A pipeline of a helper layout over the given FXC shader bytes.
    std::unique_ptr<RenderPipeline> ReferencePipeline(const RenderPipelineLayout& layout, const std::vector<std::uint8_t>& vertex, const std::vector<std::uint8_t>& pixel, NativeTextureFormat target, const std::function<void(RenderGraphicsPipelineDesc&)>& tweak = nullptr)
    {
        RenderGraphicsPipelineDesc desc;
        desc.pipelineLayout        = &layout;
        desc.vertexShader          = Shader(vertex);
        desc.pixelShader           = Shader(pixel);
        desc.depthClipEnabled      = true;
        desc.renderTargetCount     = 1;
        desc.renderTargetFormat[0] = NativePlumeResourceFormat(target);
        desc.renderTargetBlend[0]  = RenderBlendDesc::Copy();
        if (tweak)
            tweak(desc);
        auto pipeline = device->createGraphicsPipeline(desc);
        REQUIRE(pipeline);
        return pipeline;
    }

    // One full-screen draw of pipeline over the sources into a new 64x64
    // target, read back.
    std::vector<std::uint8_t> Draw(const RenderPipelineLayout& layout, const RenderPipeline& pipeline, const std::vector<Source>& sources, const void* constants, std::size_t constantBytes, NativeTextureFormat targetFormat)
    {
        auto                        target = Texture(targetFormat, kNativeTextureColorTarget);
        const RenderDescriptorRange textures(RenderDescriptorRangeType::TEXTURE, 0, std::uint32_t(sources.size()));
        auto                        set = device->createDescriptorSet(RenderDescriptorSetDesc(&textures, 1));
        REQUIRE(set);
        for (std::uint32_t index = 0; index < sources.size(); ++index)
            set->setTexture(index, sources[index].texture, RenderTextureLayout::SHADER_READ, sources[index].view);
        std::unique_ptr<RenderBuffer> constantBuffer;
        if (constants)
        {
            constantBuffer = device->createBuffer(RenderBufferDesc::UploadBuffer(std::max<std::size_t>(constantBytes, 256), RenderBufferFlag::CONSTANT));
            REQUIRE(constantBuffer);
            auto* mapped = static_cast<std::uint8_t*>(constantBuffer->map());
            REQUIRE(mapped);
            std::memcpy(mapped, constants, constantBytes);
            REQUIRE(constantBuffer->flushMappedRange());
            constantBuffer->unmap();
        }
        const RenderTexture* attachments[1] = { target.get() };
        auto                 framebuffer    = device->createFramebuffer(RenderFramebufferDesc(attachments, 1));
        REQUIRE(framebuffer);
        Submit(
            [&](RenderCommandList& commands)
            {
                for (const auto& source : sources)
                    commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(source.texture, RenderTextureLayout::SHADER_READ));
                commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(target.get(), RenderTextureLayout::COLOR_WRITE));
                commands.setFramebuffer(framebuffer.get());
                commands.setGraphicsPipelineLayout(&layout);
                commands.setPipeline(&pipeline);
                commands.setGraphicsDescriptorSet(set.get(), 0);
                if (constantBuffer)
                    commands.setGraphicsRootDescriptor(RenderBufferReference(constantBuffer.get()), 0);
                commands.setViewports(RenderViewport(0.0F, 0.0F, float(kSize), float(kSize)));
                commands.setScissors(RenderRect(0, 0, int32_t(kSize), int32_t(kSize)));
                commands.drawInstanced(3, 1, 0, 0);
            });
        return Read(*target, targetFormat);
    }

    // Fills a multisample color target with a different value in every sample
    // of every texel, using a DXBC pair that shades each sample.
    void PopulateColor(RenderTexture& texture, NativeTextureFormat format, const std::vector<std::uint8_t>& vertex, bool signedValues = false)
    {
        const char*                kPixel = signedValues ? "float4 main(float4 p : SV_Position, uint s : SV_SampleIndex) : SV_Target0 {"
                                                           " uint h = (uint(p.x) * 73856093u) ^ (uint(p.y) * 19349663u) ^ (s * 83492791u);"
                                                           " h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;"
                                                           " return float4((h & 255u) / 127.5 - 1.0, ((h >> 8) & 255u) / 127.5 - 1.0, 0.0, 1.0); }"
                                                         : "float4 main(float4 p : SV_Position, uint s : SV_SampleIndex) : SV_Target0 {"
                                                           " uint h = (uint(p.x) * 73856093u) ^ (uint(p.y) * 19349663u) ^ (s * 83492791u);"
                                                           " h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;"
                                                           " return float4((h & 255u) / 255.0, ((h >> 8) & 255u) / 255.0, ((h >> 16) & 255u) / 255.0, ((h >> 24) & 255u) / 255.0); }";
        auto                       layout = device->createPipelineLayout(RenderPipelineLayoutDesc());
        RenderGraphicsPipelineDesc desc;
        desc.pipelineLayout        = layout.get();
        desc.vertexShader          = Shader(vertex);
        desc.pixelShader           = Shader(Fxc(kPixel, "main", "ps_5_1"));
        desc.depthClipEnabled      = true;
        desc.multisampling         = RenderMultisampling(RenderSampleCount::COUNT_4);
        desc.renderTargetCount     = 1;
        desc.renderTargetFormat[0] = NativePlumeResourceFormat(format);
        desc.renderTargetBlend[0]  = RenderBlendDesc::Copy();
        auto pipeline              = device->createGraphicsPipeline(desc);
        REQUIRE(pipeline);
        const RenderTexture* attachments[1] = { &texture };
        auto                 framebuffer    = device->createFramebuffer(RenderFramebufferDesc(attachments, 1));
        REQUIRE(framebuffer);
        Submit(
            [&](RenderCommandList& commands)
            {
                commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(&texture, RenderTextureLayout::COLOR_WRITE));
                commands.setFramebuffer(framebuffer.get());
                commands.setGraphicsPipelineLayout(layout.get());
                commands.setPipeline(pipeline.get());
                commands.setViewports(RenderViewport(0.0F, 0.0F, float(kSize), float(kSize)));
                commands.setScissors(RenderRect(0, 0, int32_t(kSize), int32_t(kSize)));
                commands.drawInstanced(3, 1, 0, 0);
                commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(&texture, RenderTextureLayout::SHADER_READ));
            });
    }

    // Fills a D24S8 target: a depth that differs per sample, and stencil 0x11
    // on the left half and 0xE7 on the right.
    void PopulateDepth(RenderTexture& texture, std::uint32_t samples, const std::vector<std::uint8_t>& vertex)
    {
        static const char* kPixel =
            "float main(float4 p : SV_Position, uint s : SV_SampleIndex) : SV_Depth {"
            " uint h = (uint(p.x) * 73856093u) ^ (uint(p.y) * 19349663u) ^ (s * 83492791u);"
            " h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;"
            " return float(h & 0xFFFFFFu) / 16777216.0; }";
        REQUIRE(device->getCapabilities().dynamicStencilReference);
        auto                       layout = device->createPipelineLayout(RenderPipelineLayoutDesc());
        RenderGraphicsPipelineDesc desc;
        desc.pipelineLayout                 = layout.get();
        desc.vertexShader                   = Shader(vertex);
        desc.pixelShader                    = Shader(Fxc(kPixel, "main", "ps_5_1"));
        desc.depthClipEnabled               = true;
        desc.depthEnabled                   = true;
        desc.depthWriteEnabled              = true;
        desc.depthFunction                  = RenderComparisonFunction::ALWAYS;
        desc.stencilEnabled                 = true;
        desc.stencilReadMask                = 0xFF;
        desc.stencilWriteMask               = 0xFF;
        desc.dynamicStencilReferenceEnabled = true;
        desc.stencilFrontFace.passOp        = RenderStencilOp::REPLACE;
        desc.stencilBackFace.passOp         = RenderStencilOp::REPLACE;
        desc.multisampling                  = RenderMultisampling(samples);
        desc.depthTargetFormat              = RenderFormat::D24_UNORM_S8_UINT;
        auto pipeline                       = device->createGraphicsPipeline(desc);
        REQUIRE(pipeline);
        auto framebuffer = device->createFramebuffer(RenderFramebufferDesc(nullptr, 0, &texture));
        REQUIRE(framebuffer);
        Submit(
            [&](RenderCommandList& commands)
            {
                commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(&texture, RenderTextureLayout::DEPTH_WRITE));
                commands.setFramebuffer(framebuffer.get());
                commands.setGraphicsPipelineLayout(layout.get());
                commands.setPipeline(pipeline.get());
                commands.setViewports(RenderViewport(0.0F, 0.0F, float(kSize), float(kSize)));
                const std::uint32_t half = kSize / 2;
                commands.setScissors(RenderRect(0, 0, int32_t(half), int32_t(kSize)));
                commands.setStencilReference(0x11);
                commands.drawInstanced(3, 1, 0, 0);
                commands.setScissors(RenderRect(int32_t(half), 0, int32_t(kSize), int32_t(kSize)));
                commands.setStencilReference(0xE7);
                commands.drawInstanced(3, 1, 0, 0);
                commands.barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(&texture, RenderTextureLayout::SHADER_READ));
            });
    }
};

} // namespace

TEST_CASE("native_plume_helpers_refuse_other_backends", "[ctest][native-plume-helpers]")
{
    NoBackendDevice device;
    const auto      refused = NativePlumeHelpers::Create(device, RenderShaderFormat::DXIL);
    CHECK(!refused.object);
    REQUIRE(refused.refusal != nullptr);
    CHECK(std::string(refused.refusal) == "helper device backend");
    CHECK(device.shaders == 0);
}

TEST_CASE("native_plume_helpers_gpu", "[ctest][native-plume-helpers][native_gpu][timeout-180]")
{
    namespace probe = rerevved::tests::plume_probe;
    if (!probe::D3D12Present())
        SKIP("no D3D12 device is present");
    Rig rig;
    rig.Open();
    const auto shaderFormat = rig.iface->getCapabilities().shaderFormat;
    REQUIRE(shaderFormat == RenderShaderFormat::DXIL);

    UNSCOPED_INFO("a device format other than DXIL is refused by name and builds nothing");
    {
        const auto refused = NativePlumeHelpers::Create(*rig.device, RenderShaderFormat::SPIRV);
        CHECK(!refused.object);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "helper shader format");
    }

    auto created = NativePlumeHelpers::Create(*rig.device, shaderFormat);
    REQUIRE(created.object);
    CHECK(created.refusal == nullptr);
    auto& helpers = *created.object;

    UNSCOPED_INFO("a missing variant is refused by name, a fixed pass ignores the destination");
    {
        const auto multisampleCopy = helpers.Pipeline(NativePlumeHelperPass::Copy, true, { RenderFormat::R8G8B8A8_UNORM });
        CHECK(!multisampleCopy.pipeline);
        REQUIRE(multisampleCopy.refusal != nullptr);
        CHECK(std::string(multisampleCopy.refusal) == "helper variant");
        const auto first  = helpers.Pipeline(NativePlumeHelperPass::Gamma, false, { RenderFormat::R8G8B8A8_UNORM });
        const auto second = helpers.Pipeline(NativePlumeHelperPass::Gamma, false, { RenderFormat::UNKNOWN });
        REQUIRE(first.pipeline);
        CHECK(first.pipeline == second.pipeline);
        CHECK(helpers.Pixel(NativePlumeHelperPass::Copy, true) == nullptr);
        CHECK(helpers.Pixel(NativePlumeHelperPass::GuestWordDepth, true) != nullptr);
    }

    const auto fxcVertex = Fxc(RawSource("kReplayCopyShaderSource"), "copy_vs", "vs_5_1");
    const auto fxcOf     = [&](const char* source, const char* entry, bool single, bool depth)
    {
        return Fxc(std::string(depth ? "#define DEPTH\n" : "") + (single ? "#define SINGLE_SAMPLE\n" : "") + RawSource(source), entry, "ps_5_1");
    };

    // Runs a pass through the helper pipeline and through the FXC reference on
    // the same layout; both must write the same bytes.
    const auto run = [&](NativePlumeHelperPass pass, bool multisample, NativeTextureFormat target, const std::vector<std::uint8_t>& fxcPixel, const std::vector<Source>& sources, const void* constants, std::size_t constantBytes, std::vector<std::uint8_t>& dxilOut)
    {
        const auto helper = helpers.Pipeline(pass, multisample, { NativePlumeResourceFormat(target) });
        REQUIRE(helper.pipeline);
        auto reference      = rig.ReferencePipeline(helpers.Layout(pass), fxcVertex, fxcPixel, target);
        dxilOut             = rig.Draw(helpers.Layout(pass), *helper.pipeline, sources, constants, constantBytes, target);
        const auto expected = rig.Draw(helpers.Layout(pass), *reference, sources, constants, constantBytes, target);
        CHECK(dxilOut == expected);
        CHECK(DistinctWords(expected) > 50);
        return expected;
    };

    const auto colorSource = [&](NativeTextureFormat format, std::uint32_t seed)
    {
        auto texture = rig.Texture(format, kNativeTextureSampled | kNativeTextureCopyDest);
        rig.Upload(*texture, format, RandomWords(seed));
        return texture;
    };

    std::vector<std::uint8_t> out;

    UNSCOPED_INFO("copy writes its source texel for texel");
    {
        auto       source = colorSource(NativeTextureFormat::Rgba8, 1);
        const auto copy   = run(NativePlumeHelperPass::Copy, false, NativeTextureFormat::Rgba8, Fxc(RawSource("kReplayCopyShaderSource"), "copy_ps", "ps_5_1"), { { source.get() } }, nullptr, 0, out);
        CHECK(out == RandomWords(1));
        CHECK(copy == RandomWords(1));
    }

    UNSCOPED_INFO("gamma maps each channel through the ramp into R10G10B10A2");
    {
        auto                           source = colorSource(NativeTextureFormat::Rgba8, 2);
        std::array<std::uint32_t, 256> ramp{};
        Rng                            rng;
        rng.state = 99;
        for (auto& entry : ramp)
            entry = rng.Next();
        run(NativePlumeHelperPass::Gamma, false, NativeTextureFormat::Rgb10a2, fxcOf("kFrameGammaShaderSource", "gamma_ps", true, false), { { source.get() } }, ramp.data(), sizeof(ramp), out);
        const auto texels = RandomWords(2);
        bool       exact  = true;
        for (std::size_t pixel = 0; pixel < std::size_t(kSize) * kSize; ++pixel)
        {
            const auto word    = WordAt(texels, pixel);
            const auto channel = [&](std::uint32_t index, std::uint32_t shift)
            {
                return (ramp[index] >> shift) & 1023U;
            };
            const auto expected = channel(word & 255U, 20) | (channel((word >> 8) & 255U, 10) << 10) | (channel((word >> 16) & 255U, 0) << 20) | (3U << 30);
            exact               = exact && WordAt(out, pixel) == expected;
        }
        CHECK(exact);
    }

    UNSCOPED_INFO("single-sample frame resolve: scale, red-blue swap, offsets and the fixed16 path");
    {
        auto                  rgba = colorSource(NativeTextureFormat::Rgba8, 3);
        FrameResolveConstants plain;
        run(NativePlumeHelperPass::FrameResolve, false, NativeTextureFormat::Rgba8, fxcOf("kFrameResolveShaderSource", "resolve_frame", true, false), { { rgba.get() } }, &plain, sizeof(plain), out);
        CHECK(out == RandomWords(3));
        FrameResolveConstants swapped;
        swapped.valueScale  = 0.75F;
        swapped.swapRedBlue = 1;
        swapped.offsetX     = 3;
        swapped.offsetY     = 1;
        run(NativePlumeHelperPass::FrameResolve, false, NativeTextureFormat::Rgba8, fxcOf("kFrameResolveShaderSource", "resolve_frame", true, false), { { rgba.get() } }, &swapped, sizeof(swapped), out);
        auto                  snorm = colorSource(NativeTextureFormat::Rg16Snorm, 4);
        FrameResolveConstants fixed;
        fixed.fixed16 = 1;
        run(NativePlumeHelperPass::FrameResolve, false, NativeTextureFormat::Rg16Float, fxcOf("kFrameResolveShaderSource", "resolve_frame", true, false), { { snorm.get() } }, &fixed, sizeof(fixed), out);
    }

    UNSCOPED_INFO("multisample frame resolve: one sample, the half-up average and the plain average");
    {
        auto samples = rig.Texture(NativeTextureFormat::Rgba8, kNativeTextureColorTarget | kNativeTextureSampled, 4);
        rig.PopulateColor(*samples, NativeTextureFormat::Rgba8, fxcVertex);
        const auto            fxcPixel = fxcOf("kFrameResolveShaderSource", "resolve_frame", false, false);
        FrameResolveConstants one;
        one.sampleA = one.sampleB    = 2;
        const auto            single = run(NativePlumeHelperPass::FrameResolve, true, NativeTextureFormat::Rgba8, fxcPixel, { { samples.get() } }, &one, sizeof(one), out);
        FrameResolveConstants rounded;
        rounded.sampleA     = 0;
        rounded.sampleB     = 3;
        rounded.roundUnorm8 = 1;
        const auto average  = run(NativePlumeHelperPass::FrameResolve, true, NativeTextureFormat::Rgba8, fxcPixel, { { samples.get() } }, &rounded, sizeof(rounded), out);
        CHECK(single != average);
        FrameResolveConstants plainAverage;
        plainAverage.sampleA     = 1;
        plainAverage.sampleB     = 2;
        plainAverage.valueScale  = 0.75F;
        plainAverage.swapRedBlue = 1;
        run(NativePlumeHelperPass::FrameResolve, true, NativeTextureFormat::Rgba8, fxcPixel, { { samples.get() } }, &plainAverage, sizeof(plainAverage), out);
    }

    UNSCOPED_INFO("an Rgb10a2 slot resolves to an Rgb10a2 texture, single sample and multisample");
    {
        auto                  wide = colorSource(NativeTextureFormat::Rgb10a2, 30);
        FrameResolveConstants plain;
        run(NativePlumeHelperPass::FrameResolve, false, NativeTextureFormat::Rgb10a2, fxcOf("kFrameResolveShaderSource", "resolve_frame", true, false), { { wide.get() } }, &plain, sizeof(plain), out);
        auto samples = rig.Texture(NativeTextureFormat::Rgb10a2, kNativeTextureColorTarget | kNativeTextureSampled, 4);
        rig.PopulateColor(*samples, NativeTextureFormat::Rgb10a2, fxcVertex);
        FrameResolveConstants averaged;
        averaged.sampleA = 0;
        averaged.sampleB = 3;
        run(NativePlumeHelperPass::FrameResolve, true, NativeTextureFormat::Rgb10a2, fxcOf("kFrameResolveShaderSource", "resolve_frame", false, false), { { samples.get() } }, &averaged, sizeof(averaged), out);
    }

    UNSCOPED_INFO("multisample fixed16 resolve averages two Rg16Snorm samples into halves");
    {
        auto samples = rig.Texture(NativeTextureFormat::Rg16Snorm, kNativeTextureColorTarget | kNativeTextureSampled, 4);
        rig.PopulateColor(*samples, NativeTextureFormat::Rg16Snorm, fxcVertex, true);
        FrameResolveConstants fixed;
        fixed.sampleA = 0;
        fixed.sampleB = 3;
        fixed.fixed16 = 1;
        run(NativePlumeHelperPass::FrameResolve, true, NativeTextureFormat::Rg16Float, fxcOf("kFrameResolveShaderSource", "resolve_frame", false, false), { { samples.get() } }, &fixed, sizeof(fixed), out);
        FrameResolveConstants one;
        one.sampleA = one.sampleB = 1;
        one.fixed16               = 1;
        run(NativePlumeHelperPass::FrameResolve, true, NativeTextureFormat::Rg16Float, fxcOf("kFrameResolveShaderSource", "resolve_frame", false, false), { { samples.get() } }, &one, sizeof(one), out);
    }

    UNSCOPED_INFO("a depth source resolves to an R32_FLOAT frame texture, single sample and multisample");
    {
        for (const std::uint32_t samples : { 1U, 4U })
        {
            auto depth = rig.Texture(NativeTextureFormat::Depth24Stencil8, kNativeTextureDepthTarget | kNativeTextureSampled, samples);
            rig.PopulateDepth(*depth, samples, fxcVertex);
            FrameResolveConstants constants;
            constants.sampleA = constants.sampleB = samples == 4 ? 3 : 0;
            run(NativePlumeHelperPass::FrameResolve, samples == 4, NativeTextureFormat::R32Float, fxcOf("kFrameResolveShaderSource", "resolve_frame", samples == 1, false), { { depth.get() } }, &constants, sizeof(constants), out);
        }
    }

    UNSCOPED_INFO("guest-word color packs RGBA8, RGB10A2 and fixed16 words, single sample and multisample");
    {
        auto               rgba = colorSource(NativeTextureFormat::Rgba8, 5);
        GuestWordConstants bytes;
        run(NativePlumeHelperPass::GuestWordColor, false, NativeTextureFormat::R32Uint, fxcOf("kFrameGuestWordShaderSource", "resolve_guest_words", true, false), { { rgba.get() } }, &bytes, sizeof(bytes), out);
        CHECK(out == RandomWords(5));
        auto               wide = colorSource(NativeTextureFormat::Rgb10a2, 6);
        GuestWordConstants wideConstants;
        wideConstants.packing = 2;
        run(NativePlumeHelperPass::GuestWordColor, false, NativeTextureFormat::R32Uint, fxcOf("kFrameGuestWordShaderSource", "resolve_guest_words", true, false), { { wide.get() } }, &wideConstants, sizeof(wideConstants), out);
        auto               snorm = colorSource(NativeTextureFormat::Rg16Snorm, 7);
        GuestWordConstants halves;
        halves.packing = 4;
        halves.offsetX = 2;
        run(NativePlumeHelperPass::GuestWordColor, false, NativeTextureFormat::R32Uint, fxcOf("kFrameGuestWordShaderSource", "resolve_guest_words", true, false), { { snorm.get() } }, &halves, sizeof(halves), out);

        auto samples = rig.Texture(NativeTextureFormat::Rgba8, kNativeTextureColorTarget | kNativeTextureSampled, 4);
        rig.PopulateColor(*samples, NativeTextureFormat::Rgba8, fxcVertex);
        GuestWordConstants averaged;
        averaged.sampleA = 0;
        averaged.sampleB = 3;
        run(NativePlumeHelperPass::GuestWordColor, true, NativeTextureFormat::R32Uint, fxcOf("kFrameGuestWordShaderSource", "resolve_guest_words", false, false), { { samples.get() } }, &averaged, sizeof(averaged), out);
        auto wideSamples = rig.Texture(NativeTextureFormat::Rgb10a2, kNativeTextureColorTarget | kNativeTextureSampled, 4);
        rig.PopulateColor(*wideSamples, NativeTextureFormat::Rgb10a2, fxcVertex);
        GuestWordConstants wideAveraged;
        wideAveraged.sampleA = 1;
        wideAveraged.sampleB = 2;
        wideAveraged.packing = 2;
        run(NativePlumeHelperPass::GuestWordColor, true, NativeTextureFormat::R32Uint, fxcOf("kFrameGuestWordShaderSource", "resolve_guest_words", false, false), { { wideSamples.get() } }, &wideAveraged, sizeof(wideAveraged), out);
    }

    UNSCOPED_INFO("multisample guest-word fixed16 words average two Rg16Snorm samples");
    {
        auto samples = rig.Texture(NativeTextureFormat::Rg16Snorm, kNativeTextureColorTarget | kNativeTextureSampled, 4);
        rig.PopulateColor(*samples, NativeTextureFormat::Rg16Snorm, fxcVertex, true);
        GuestWordConstants halves;
        halves.sampleA = 0;
        halves.sampleB = 3;
        halves.packing = 4;
        run(NativePlumeHelperPass::GuestWordColor, true, NativeTextureFormat::R32Uint, fxcOf("kFrameGuestWordShaderSource", "resolve_guest_words", false, false), { { samples.get() } }, &halves, sizeof(halves), out);
        halves.sampleB = 0;
        run(NativePlumeHelperPass::GuestWordColor, true, NativeTextureFormat::R32Uint, fxcOf("kFrameGuestWordShaderSource", "resolve_guest_words", false, false), { { samples.get() } }, &halves, sizeof(halves), out);
    }

    UNSCOPED_INFO("guest-word depth packs depth and the stencil plane, single sample and multisample");
    {
        REQUIRE(rig.device->getCapabilities().stencilView);
        for (const std::uint32_t samples : { 1U, 4U })
        {
            auto depth = rig.Texture(NativeTextureFormat::Depth24Stencil8, kNativeTextureDepthTarget | kNativeTextureSampled, samples);
            rig.PopulateDepth(*depth, samples, fxcVertex);
            auto stencil = CreateNativePlumeStencilView(*rig.device, *depth, shaderFormat);
            REQUIRE(stencil.object);
            GuestWordConstants constants;
            constants.sampleA = constants.sampleB = samples == 4 ? 2 : 0;
            run(NativePlumeHelperPass::GuestWordDepth, samples == 4, NativeTextureFormat::R32Uint, fxcOf("kFrameGuestWordShaderSource", "resolve_guest_words", samples == 1, true), { { depth.get() }, { depth.get(), stencil.object.get() } }, &constants, sizeof(constants), out);
            bool stencilsPlaced = true;
            for (std::uint32_t y = 0; y < kSize; ++y)
                for (std::uint32_t x = 0; x < kSize; ++x)
                    stencilsPlaced = stencilsPlaced && (WordAt(out, std::size_t(y) * kSize + x) & 255U) == (x < kSize / 2 ? 0x11U : 0xE7U);
            CHECK(stencilsPlaced);
        }
    }

    UNSCOPED_INFO("surface depth converts guest depth words to float depth");
    {
        auto               words = colorSource(NativeTextureFormat::R32Uint, 8);
        GuestWordConstants constants;
        run(NativePlumeHelperPass::SurfaceDepth, false, NativeTextureFormat::R32Float, Fxc(RawSource("kSurfaceDepthShaderSource"), "convert_depth", "ps_5_1"), { { words.get() } }, &constants, sizeof(constants), out);
        const auto texels = RandomWords(8);
        bool       exact  = true;
        for (std::size_t pixel = 0; pixel < std::size_t(kSize) * kSize; ++pixel)
        {
            const std::uint32_t depth    = WordAt(texels, pixel) >> 8;
            const float         expected = float(depth + (depth >> 23)) * (1.0F / 16777216.0F);
            std::uint32_t       bits;
            std::memcpy(&bits, &expected, 4);
            exact = exact && WordAt(out, pixel) == bits;
        }
        CHECK(exact);
        GuestWordConstants shifted;
        shifted.offsetX = 2;
        shifted.offsetY = 5;
        run(NativePlumeHelperPass::SurfaceDepth, false, NativeTextureFormat::R32Float, Fxc(RawSource("kSurfaceDepthShaderSource"), "convert_depth", "ps_5_1"), { { words.get() } }, &shifted, sizeof(shifted), out);
    }

    std::cout << "Plume D3D12 ran FXC DXBC pipelines on the helper layouts and the DXIL helpers matched them byte for byte\n";
}
