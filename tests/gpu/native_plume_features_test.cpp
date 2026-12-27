// The Plume production objects against what the device can do: partial sample
// masks, blend constants, castable guest-word textures and stencil plane
// views. A recording device proves what is passed to Plume and that an absent
// feature is a named refusal that creates nothing; real devices (D3D12 and,
// where a Vulkan driver exists, Vulkan) create the objects.

#include "gpu/plume/native_plume_objects.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include "native_plume_backend_probe.h"
#include "native_recording_vulkan_helpers.h"

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <format>
#include <plume_d3d12.h>
#include <wrl/client.h>
#endif

using namespace rerevved::gpu;
using namespace plume;

namespace
{

struct Seen
{
    int                        textures = 0, pipelines = 0, views = 0;
    RenderTextureDesc          texture;
    std::vector<RenderFormat>  casts;
    RenderTextureViewDesc      view;
    RenderGraphicsPipelineDesc pipeline;
};

class FakeView final : public RenderTextureView
{
public:
    explicit FakeView(bool valid)
    : valid_(valid)
    {
    }

    bool isValid() const override
    {
        return valid_;
    }

private:
    bool valid_;
};

class FakeTexture final : public RenderTexture
{
public:
    bool invalidViews = false;

    explicit FakeTexture(Seen& seen)
    : seen_(seen)
    {
    }

    std::unique_ptr<RenderTextureView> createTextureView(const RenderTextureViewDesc& desc) const override
    {
        ++seen_.views;
        seen_.view = desc;
        return std::make_unique<FakeView>(!invalidViews);
    }

    void setName(const std::string&) override
    {
    }

private:
    Seen& seen_;
};

class FakePipeline final : public RenderPipeline
{
public:
    void setName(const std::string&) override
    {
    }

    RenderPipelineProgram getProgram(const std::string&) const override
    {
        return {};
    }
};

// A device that records what it is asked to create and fails every other call.
class FakeDevice final : public RenderDevice
{
public:
    RenderDeviceCapabilities capabilities;
    Seen                     seen;

    std::unique_ptr<RenderTexture> createTexture(const RenderTextureDesc& desc) override
    {
        ++seen.textures;
        seen.texture = desc;
        seen.casts.assign(desc.castableFormats, desc.castableFormats + desc.castableFormatsCount);
        seen.texture.castableFormats = nullptr;
        return std::make_unique<FakeTexture>(seen);
    }

    std::unique_ptr<RenderPipeline> createGraphicsPipeline(const RenderGraphicsPipelineDesc& desc) override
    {
        ++seen.pipelines;
        seen.pipeline = desc;
        return std::make_unique<FakePipeline>();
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

    std::unique_ptr<RenderShader> createShader(const void*, uint64_t, const char*, RenderShaderFormat) override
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
    RenderDeviceDescription description;
};

NativeGraphicsPipelineDesc BasicPipeline()
{
    NativeGraphicsPipelineDesc desc;
    desc.renderTargetCount = 1;
    desc.targetFormats[0]  = NativeDrawReplayTargetFormat::Rgba8;
    return desc;
}

NativeTextureDesc GuestWordTexture()
{
    NativeTextureDesc desc;
    desc.width    = 64;
    desc.height   = 64;
    desc.format   = NativeTextureFormat::R32Uint;
    desc.usage    = kNativeTextureSampled | kNativeTextureCopyDest;
    desc.castable = true;
    return desc;
}

} // namespace

TEST_CASE("native_plume_sample_mask_and_blend_constants", "[ctest][native-plume-features]")
{
    FakeDevice device;
    auto&      caps = device.capabilities;

    SECTION("a full mask and a plain blend need no feature")
    {
        auto desc             = BasicPipeline();
        desc.sampleCount      = 4;
        desc.rasterSampleMask = 0xFU;
        REQUIRE(NativePlumeGraphicsPipelineRefusal(caps, desc) == nullptr);
        const auto created = CreateNativePlumeGraphicsPipeline(device, nullptr, nullptr, nullptr, desc);
        REQUIRE(created.object);
        UNSCOPED_INFO("the pipeline keeps the all-ones mask and static blend constants");
        CHECK(device.seen.pipeline.sampleMask == UINT32_MAX);
        CHECK(!device.seen.pipeline.dynamicBlendConstantsEnabled);
    }
    SECTION("bits above the sample count do not make a mask partial")
    {
        auto desc             = BasicPipeline();
        desc.sampleCount      = 1;
        desc.rasterSampleMask = 0x1U;
        CHECK(NativePlumeGraphicsPipelineRefusal(caps, desc) == nullptr);
        desc.sampleCount      = 4;
        desc.rasterSampleMask = 0xFFFFFFFFU;
        CHECK(NativePlumeGraphicsPipelineRefusal(caps, desc) == nullptr);
    }
    SECTION("a mask that clears a sample is refused by name where the device lacks it")
    {
        auto desc             = BasicPipeline();
        desc.sampleCount      = 4;
        desc.rasterSampleMask = 9;
        REQUIRE(NativePlumeGraphicsPipelineRefusal(caps, desc) != nullptr);
        CHECK(std::string(NativePlumeGraphicsPipelineRefusal(caps, desc)) == "sample mask");
        const auto refused = CreateNativePlumeGraphicsPipeline(device, nullptr, nullptr, nullptr, desc);
        CHECK(!refused.object);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "sample mask");
        UNSCOPED_INFO("a refused pipeline asks the device for nothing");
        CHECK(device.seen.pipelines == 0);
    }
    SECTION("a mask that clears a sample is passed to the pipeline where the device has it")
    {
        caps.sampleMaskSupported = true;
        auto desc                = BasicPipeline();
        desc.sampleCount         = 4;
        desc.rasterSampleMask    = 9;
        REQUIRE(NativePlumeGraphicsPipelineRefusal(caps, desc) == nullptr);
        const auto created = CreateNativePlumeGraphicsPipeline(device, nullptr, nullptr, nullptr, desc);
        REQUIRE(created.object);
        CHECK(created.refusal == nullptr);
        CHECK(device.seen.pipeline.sampleMask == 9);
        CHECK(device.seen.pipeline.multisampling.sampleCount == 4);
    }
    SECTION("only a blend that is on and reads the constant color uses blend constants")
    {
        auto desc = BasicPipeline();
        CHECK(!NativePlumeUsesBlendConstants(desc));
        desc.blend.sourceColor = NativeDrawReplayBlendFactor::BlendFactor;
        UNSCOPED_INFO("a disabled blend ignores its factors");
        CHECK(!NativePlumeUsesBlendConstants(desc));
        desc.blend.enabled = true;
        CHECK(NativePlumeUsesBlendConstants(desc));
        for (const auto factor : { NativeDrawReplayBlendFactor::BlendFactor, NativeDrawReplayBlendFactor::InverseBlendFactor })
        {
            desc.blend                  = {};
            desc.blend.enabled          = true;
            desc.blend.destinationAlpha = factor;
            CHECK(NativePlumeUsesBlendConstants(desc));
            desc.blend.destinationAlpha = NativeDrawReplayBlendFactor::One;
            desc.blend.sourceAlpha      = factor;
            CHECK(NativePlumeUsesBlendConstants(desc));
            desc.blend.sourceAlpha      = NativeDrawReplayBlendFactor::One;
            desc.blend.destinationColor = factor;
            CHECK(NativePlumeUsesBlendConstants(desc));
        }
        desc.blend.enabled          = true;
        desc.blend.sourceColor      = NativeDrawReplayBlendFactor::SourceAlpha;
        desc.blend.destinationColor = NativeDrawReplayBlendFactor::InverseSourceAlpha;
        CHECK(!NativePlumeUsesBlendConstants(desc));
    }
    SECTION("an extra target's blend counts only while the pipeline binds that target")
    {
        auto desc                              = BasicPipeline();
        desc.extraTargetCount                  = 1;
        desc.extraTargets[0].blend.enabled     = true;
        desc.extraTargets[0].blend.sourceColor = NativeDrawReplayBlendFactor::InverseBlendFactor;
        CHECK(!NativePlumeUsesBlendConstants(desc));
        desc.renderTargetCount = 2;
        desc.targetFormats[1]  = NativeDrawReplayTargetFormat::Rgba8;
        CHECK(NativePlumeUsesBlendConstants(desc));
    }
    SECTION("a blend on the constant color is refused by name where the device lacks it and flagged dynamic where it has it")
    {
        auto desc              = BasicPipeline();
        desc.blend.enabled     = true;
        desc.blend.sourceColor = NativeDrawReplayBlendFactor::BlendFactor;
        REQUIRE(NativePlumeGraphicsPipelineRefusal(caps, desc) != nullptr);
        CHECK(std::string(NativePlumeGraphicsPipelineRefusal(caps, desc)) == "dynamic blend constants");
        const auto refused = CreateNativePlumeGraphicsPipeline(device, nullptr, nullptr, nullptr, desc);
        CHECK(!refused.object);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "dynamic blend constants");
        CHECK(device.seen.pipelines == 0);

        caps.dynamicBlendConstants = true;
        const auto created         = CreateNativePlumeGraphicsPipeline(device, nullptr, nullptr, nullptr, desc);
        REQUIRE(created.object);
        CHECK(device.seen.pipeline.dynamicBlendConstantsEnabled);
        CHECK(device.seen.pipeline.renderTargetBlend[0].srcBlend == RenderBlend::BLEND_FACTOR);
    }
    SECTION("a mask and a blend constant name the mask first, then the blend")
    {
        auto desc              = BasicPipeline();
        desc.sampleCount       = 4;
        desc.rasterSampleMask  = 9;
        desc.blend.enabled     = true;
        desc.blend.sourceColor = NativeDrawReplayBlendFactor::BlendFactor;
        CHECK(std::string(NativePlumeGraphicsPipelineRefusal(caps, desc)) == "sample mask");
        caps.sampleMaskSupported = true;
        CHECK(std::string(NativePlumeGraphicsPipelineRefusal(caps, desc)) == "dynamic blend constants");
    }
}

TEST_CASE("native_plume_castable_and_stencil_views", "[ctest][native-plume-features]")
{
    FakeDevice device;
    auto&      caps = device.capabilities;

    SECTION("a castable texture is refused by name where the device cannot cast formats, and creates nothing")
    {
        const auto refused = CreateNativePlumeTexture(device, GuestWordTexture());
        CHECK(!refused.object);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "castable texture formats");
        CHECK(device.seen.textures == 0);
    }
    SECTION("a castable texture names the guest-word formats where the device can cast them")
    {
        caps.castableFormats = true;
        const auto created   = CreateNativePlumeTexture(device, GuestWordTexture());
        REQUIRE(created.object);
        CHECK(created.refusal == nullptr);
        CHECK(device.seen.texture.format == RenderFormat::R32_UINT);
        CHECK(device.seen.casts == std::vector<RenderFormat>{ RenderFormat::R32_UINT, RenderFormat::R8G8B8A8_UNORM, RenderFormat::R10G10B10A2_UNORM, RenderFormat::R16G16_FLOAT });
    }
    SECTION("a texture that is not castable names no formats")
    {
        caps.castableFormats = true;
        auto desc            = GuestWordTexture();
        desc.castable        = false;
        REQUIRE(CreateNativePlumeTexture(device, desc).object);
        CHECK(device.seen.casts.empty());
    }
    SECTION("the placement and target refusals are unchanged")
    {
        NativeTextureDesc aligned;
        aligned.alignment = 65536;
        CHECK(std::string(NativePlumeTextureRefusal(caps, aligned)) == "texture placement alignment");
        NativeTextureDesc mipped;
        mipped.usage     = kNativeTextureColorTarget;
        mipped.mipLevels = 2;
        CHECK(std::string(NativePlumeTextureRefusal(caps, mipped)) == "render target array or mip chain");
        NativeTextureDesc plain;
        plain.mipLevels = 4;
        CHECK(NativePlumeTextureRefusal(caps, plain) == nullptr);
    }
    SECTION("a cube is square with six faces; any other six-slice array is a plain array")
    {
        caps.castableFormats = true;
        auto desc            = GuestWordTexture();
        desc.arraySize       = 6;
        CHECK(NativePlumeIsCube(desc));
        REQUIRE(CreateNativePlumeTexture(device, desc).object);
        CHECK((device.seen.texture.flags & RenderTextureFlag::CUBE) != 0);
        desc.height = 32;
        CHECK(!NativePlumeIsCube(desc));
        REQUIRE(CreateNativePlumeTexture(device, desc).object);
        CHECK((device.seen.texture.flags & RenderTextureFlag::CUBE) == 0);
        desc.height    = 64;
        desc.arraySize = 4;
        CHECK(!NativePlumeIsCube(desc));
        REQUIRE(CreateNativePlumeTexture(device, desc).object);
        CHECK((device.seen.texture.flags & RenderTextureFlag::CUBE) == 0);
    }
    SECTION("a cast view needs the device feature and a guest-word format")
    {
        FakeTexture texture(device.seen);
        const auto  desc    = GuestWordTexture();
        const auto  refused = CreateNativePlumeCastView(device, texture, desc, NativeTextureFormat::Rgba8, NativePlumeViewKind::Array);
        CHECK(!refused.object);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "castable texture formats");
        CHECK(device.seen.views == 0);

        caps.castableFormats = true;
        for (const auto& [format, view] : { std::pair{ NativeTextureFormat::Rgba8, RenderFormat::R8G8B8A8_UNORM },
                                            std::pair{ NativeTextureFormat::Rgb10a2, RenderFormat::R10G10B10A2_UNORM },
                                            std::pair{ NativeTextureFormat::Rg16Float, RenderFormat::R16G16_FLOAT },
                                            std::pair{ NativeTextureFormat::R32Uint, RenderFormat::R32_UINT } })
        {
            const auto created = CreateNativePlumeCastView(device, texture, desc, format, NativePlumeViewKind::Array);
            REQUIRE(created.object);
            CHECK(device.seen.view.format == view);
            CHECK(device.seen.view.dimension == RenderTextureViewDimension::TEXTURE_2D);
            CHECK(!device.seen.view.stencilPlane);
        }
        const int  views = device.seen.views;
        const auto bad   = CreateNativePlumeCastView(device, texture, desc, NativeTextureFormat::Bc1, NativePlumeViewKind::Array);
        CHECK(!bad.object);
        REQUIRE(bad.refusal != nullptr);
        CHECK(std::string(bad.refusal) == "castable view format");
        CHECK(device.seen.views == views);
    }
    SECTION("a castable texture is also viewed as its own format, whichever it is")
    {
        caps.castableFormats = true;
        FakeTexture texture(device.seen);
        for (const auto& [format, view] : { std::pair{ NativeTextureFormat::R32Float, RenderFormat::R32_FLOAT }, std::pair{ NativeTextureFormat::Rg16Snorm, RenderFormat::R16G16_SNORM } })
        {
            auto desc      = GuestWordTexture();
            desc.format    = format;
            const auto own = CreateNativePlumeCastView(device, texture, desc, format, NativePlumeViewKind::Array);
            REQUIRE(own.object);
            CHECK(device.seen.view.format == view);
            UNSCOPED_INFO("and as the word format");
            REQUIRE(CreateNativePlumeCastView(device, texture, desc, NativeTextureFormat::R32Uint, NativePlumeViewKind::Array).object);
        }
        UNSCOPED_INFO("a format that is neither the texture's own nor a guest-word format is refused");
        auto desc   = GuestWordTexture();
        desc.format = NativeTextureFormat::R32Float;
        CHECK(!CreateNativePlumeCastView(device, texture, desc, NativeTextureFormat::Rg16Snorm, NativePlumeViewKind::Array).object);
    }
    SECTION("the caller picks a cube or an array view; a cube view needs a cube texture")
    {
        caps.castableFormats = true;
        FakeTexture texture(device.seen);
        auto        desc = GuestWordTexture();
        desc.arraySize   = 6;
        REQUIRE(CreateNativePlumeCastView(device, texture, desc, NativeTextureFormat::Rgba8, NativePlumeViewKind::Cube).object);
        CHECK(device.seen.view.dimension == RenderTextureViewDimension::TEXTURE_CUBE);
        UNSCOPED_INFO("a square six-slice texture is also viewable as a 2D array");
        REQUIRE(CreateNativePlumeCastView(device, texture, desc, NativeTextureFormat::Rgba8, NativePlumeViewKind::Array).object);
        CHECK(device.seen.view.dimension == RenderTextureViewDimension::TEXTURE_2D);
        CHECK(device.seen.view.arraySize == UINT32_MAX);
        desc.height        = 32;
        const int  views   = device.seen.views;
        const auto refused = CreateNativePlumeCastView(device, texture, desc, NativeTextureFormat::Rgba8, NativePlumeViewKind::Cube);
        CHECK(!refused.object);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "cube view of a non-cube texture");
        CHECK(device.seen.views == views);
        REQUIRE(CreateNativePlumeCastView(device, texture, desc, NativeTextureFormat::Rgba8, NativePlumeViewKind::Array).object);
    }
    SECTION("a view without its native object is a named refusal and returns nothing")
    {
        caps.castableFormats = true;
        caps.stencilView     = true;
        FakeTexture texture(device.seen);
        texture.invalidViews = true;
        const auto cast      = CreateNativePlumeCastView(device, texture, GuestWordTexture(), NativeTextureFormat::Rgba8, NativePlumeViewKind::Array);
        CHECK(!cast.object);
        REQUIRE(cast.refusal != nullptr);
        CHECK(std::string(cast.refusal) == "texture view creation");
        const auto stencil = CreateNativePlumeStencilView(device, texture, RenderShaderFormat::DXIL);
        CHECK(!stencil.object);
        REQUIRE(stencil.refusal != nullptr);
        CHECK(std::string(stencil.refusal) == "texture view creation");
        texture.invalidViews = false;
        CHECK(CreateNativePlumeCastView(device, texture, GuestWordTexture(), NativeTextureFormat::Rgba8, NativePlumeViewKind::Array).object);
    }
    SECTION("a stencil plane view needs the device feature")
    {
        FakeTexture texture(device.seen);
        const auto  refused = CreateNativePlumeStencilView(device, texture, RenderShaderFormat::DXIL);
        CHECK(!refused.object);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "stencil plane view");
        CHECK(device.seen.views == 0);

        caps.stencilView   = true;
        const auto created = CreateNativePlumeStencilView(device, texture, RenderShaderFormat::DXIL);
        REQUIRE(created.object);
        CHECK(device.seen.view.stencilPlane);
        CHECK(device.seen.view.format == RenderFormat::D24_UNORM_S8_UINT);
        CHECK(device.seen.view.dimension == RenderTextureViewDimension::TEXTURE_2D);
    }
    SECTION("the stencil reads from the green channel on both APIs")
    {
        caps.stencilView = true;
        FakeTexture texture(device.seen);
        const auto  isIdentity = [](const RenderComponentMapping& mapping)
        {
            return mapping.r == RenderSwizzle::IDENTITY && mapping.g == RenderSwizzle::IDENTITY && mapping.b == RenderSwizzle::IDENTITY && mapping.a == RenderSwizzle::IDENTITY;
        };
        REQUIRE(CreateNativePlumeStencilView(device, texture, RenderShaderFormat::DXIL).object);
        UNSCOPED_INFO("D3D12 already returns the stencil in green");
        CHECK(isIdentity(device.seen.view.componentMapping));
        REQUIRE(CreateNativePlumeStencilView(device, texture, RenderShaderFormat::SPIRV).object);
        UNSCOPED_INFO("Vulkan returns it in red, so green takes red, red and blue are zero and alpha is not forced to one");
        const auto& mapping = device.seen.view.componentMapping;
        CHECK(mapping.r == RenderSwizzle::ZERO);
        CHECK(mapping.g == RenderSwizzle::R);
        CHECK(mapping.b == RenderSwizzle::ZERO);
        CHECK(mapping.a == RenderSwizzle::IDENTITY);
        CHECK(mapping.a != RenderSwizzle::ONE);
    }
}

#if defined(_WIN32)

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

namespace vkb = rerevved::tests::vulkan_bench;

// Fullscreen triangle vertex shader and white pixel shader, SPIR-V from dxc -spirv (HLSL in plume_fork_features_test.cpp).
const std::vector<std::uint32_t> kVertexSpirv = {
    0x07230203,
    0x00010300,
    0x000e0000,
    0x0000001f,
    0x00000000,
    0x00020011,
    0x00000001,
    0x0003000e,
    0x00000000,
    0x00000001,
    0x0007000f,
    0x00000000,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00000002,
    0x00000003,
    0x00030003,
    0x00000005,
    0x00000258,
    0x00040005,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00040047,
    0x00000002,
    0x0000000b,
    0x0000002a,
    0x00040047,
    0x00000003,
    0x0000000b,
    0x00000000,
    0x00040015,
    0x00000004,
    0x00000020,
    0x00000000,
    0x0004002b,
    0x00000004,
    0x00000005,
    0x00000001,
    0x0004002b,
    0x00000004,
    0x00000006,
    0x00000002,
    0x00030016,
    0x00000007,
    0x00000020,
    0x0004002b,
    0x00000007,
    0x00000008,
    0x40000000,
    0x0004002b,
    0x00000007,
    0x00000009,
    0x3f800000,
    0x00040017,
    0x0000000a,
    0x00000007,
    0x00000002,
    0x0005002c,
    0x0000000a,
    0x0000000b,
    0x00000009,
    0x00000009,
    0x0004002b,
    0x00000007,
    0x0000000c,
    0x00000000,
    0x00040020,
    0x0000000d,
    0x00000001,
    0x00000004,
    0x00040017,
    0x0000000e,
    0x00000007,
    0x00000004,
    0x00040020,
    0x0000000f,
    0x00000003,
    0x0000000e,
    0x00020013,
    0x00000010,
    0x00030021,
    0x00000011,
    0x00000010,
    0x0004003b,
    0x0000000d,
    0x00000002,
    0x00000001,
    0x0004003b,
    0x0000000f,
    0x00000003,
    0x00000003,
    0x00050036,
    0x00000010,
    0x00000001,
    0x00000000,
    0x00000011,
    0x000200f8,
    0x00000012,
    0x0004003d,
    0x00000004,
    0x00000013,
    0x00000002,
    0x000500c4,
    0x00000004,
    0x00000014,
    0x00000013,
    0x00000005,
    0x000500c7,
    0x00000004,
    0x00000015,
    0x00000014,
    0x00000006,
    0x00040070,
    0x00000007,
    0x00000016,
    0x00000015,
    0x000500c7,
    0x00000004,
    0x00000017,
    0x00000013,
    0x00000006,
    0x00040070,
    0x00000007,
    0x00000018,
    0x00000017,
    0x00050050,
    0x0000000a,
    0x00000019,
    0x00000016,
    0x00000018,
    0x0005008e,
    0x0000000a,
    0x0000001a,
    0x00000019,
    0x00000008,
    0x00050083,
    0x0000000a,
    0x0000001b,
    0x0000001a,
    0x0000000b,
    0x00050051,
    0x00000007,
    0x0000001c,
    0x0000001b,
    0x00000000,
    0x00050051,
    0x00000007,
    0x0000001d,
    0x0000001b,
    0x00000001,
    0x00070050,
    0x0000000e,
    0x0000001e,
    0x0000001c,
    0x0000001d,
    0x0000000c,
    0x00000009,
    0x0003003e,
    0x00000003,
    0x0000001e,
    0x000100fd,
    0x00010038,
};

const std::vector<std::uint32_t> kWhiteSpirv = {
    0x07230203,
    0x00010300,
    0x000e0000,
    0x0000000b,
    0x00000000,
    0x00020011,
    0x00000001,
    0x0003000e,
    0x00000000,
    0x00000001,
    0x0006000f,
    0x00000004,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00000002,
    0x00030010,
    0x00000001,
    0x00000007,
    0x00030003,
    0x00000005,
    0x00000258,
    0x00070005,
    0x00000002,
    0x2e74756f,
    0x2e726176,
    0x545f5653,
    0x65677261,
    0x00000074,
    0x00040005,
    0x00000001,
    0x6e69616d,
    0x00000000,
    0x00040047,
    0x00000002,
    0x0000001e,
    0x00000000,
    0x00030016,
    0x00000003,
    0x00000020,
    0x0004002b,
    0x00000003,
    0x00000004,
    0x3f800000,
    0x00040017,
    0x00000005,
    0x00000003,
    0x00000004,
    0x0007002c,
    0x00000005,
    0x00000006,
    0x00000004,
    0x00000004,
    0x00000004,
    0x00000004,
    0x00040020,
    0x00000007,
    0x00000003,
    0x00000005,
    0x00020013,
    0x00000008,
    0x00030021,
    0x00000009,
    0x00000008,
    0x0004003b,
    0x00000007,
    0x00000002,
    0x00000003,
    0x00050036,
    0x00000008,
    0x00000001,
    0x00000000,
    0x00000009,
    0x000200f8,
    0x0000000a,
    0x0003003e,
    0x00000002,
    0x00000006,
    0x000100fd,
    0x00010038,
};

struct Gpu
{
    bool                             vulkan = false;
    std::unique_ptr<RenderInterface> iface;
    std::unique_ptr<RenderDevice>    device;

    // The API is present on this machine, so a failure here fails the case.
    void Open(bool useVulkan)
    {
        vulkan = useVulkan;
        iface  = vulkan ? vkb::CreateInterface() : CreateD3D12Interface();
        REQUIRE(iface);
        device = iface->createDevice();
        REQUIRE(device);
    }

    // The vertex or the pixel shader of a plain white fullscreen triangle.
    std::unique_ptr<RenderShader> Shader(bool vertex)
    {
        std::vector<std::uint8_t> bytes;
        if (vulkan)
        {
            const auto& words = vertex ? kVertexSpirv : kWhiteSpirv;
            bytes.resize(words.size() * 4);
            std::memcpy(bytes.data(), words.data(), bytes.size());
        }
        else
        {
            const char*                      source = vertex ? "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }"
                                                             : "float4 main() : SV_Target { return float4(1.0, 1.0, 1.0, 1.0); }";
            Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
            const auto                       hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", vertex ? "vs_5_1" : "ps_5_1", 0, 0, &code, &errors);
            REQUIRE(SUCCEEDED(hr));
            const auto* data = static_cast<const std::uint8_t*>(code->GetBufferPointer());
            bytes.assign(data, data + code->GetBufferSize());
        }
        return device->createShader(bytes.data(), bytes.size(), "main", vulkan ? RenderShaderFormat::SPIRV : RenderShaderFormat::DXIL);
    }

    bool Valid(const RenderPipeline& pipeline) const
    {
        return vulkan ? vkb::PipelineValid(&pipeline) : static_cast<const D3D12Pipeline&>(pipeline).isValid();
    }
};

} // namespace

TEST_CASE("native_plume_features_gpu", "[ctest][native-plume-features][native_gpu][timeout-180]")
{
    namespace probe  = rerevved::tests::plume_probe;
    const bool d3d12 = probe::D3D12Present(), vulkanPresent = probe::VulkanPresent();
    if (!d3d12 && !vulkanPresent)
        SKIP("neither a D3D12 nor a Vulkan device is present");
    for (const bool vulkan : { false, true })
    {
        INFO(std::format("backend {}", vulkan ? "Vulkan" : "D3D12"));
        if (!(vulkan ? vulkanPresent : d3d12))
        {
            std::cout << std::format("{} is not present on this machine; its half is skipped\n", vulkan ? "Vulkan" : "D3D12");
            continue;
        }
        Gpu gpu;
        gpu.Open(vulkan);
        const auto  name = vulkan ? "Vulkan" : "D3D12";
        const auto& caps = gpu.device->getCapabilities();
        std::cout << std::format("{} caps: sampleMask {} blendConstants {} castable {} stencilView {}\n", name, caps.sampleMaskSupported, caps.dynamicBlendConstants, caps.castableFormats, caps.stencilView);

        UNSCOPED_INFO("a pipeline with a partial sample mask and a blend on the constant color is created or refused by name");
        auto layout = CreateNativePlumeDrawLayout(*gpu.device, 0);
        REQUIRE(layout);
        auto vertex = gpu.Shader(true);
        auto pixel  = gpu.Shader(false);
        REQUIRE(vertex);
        REQUIRE(pixel);
        auto desc                   = BasicPipeline();
        desc.sampleCount            = 4;
        desc.rasterSampleMask       = 9;
        desc.blend.enabled          = true;
        desc.blend.sourceColor      = NativeDrawReplayBlendFactor::BlendFactor;
        desc.blend.destinationColor = NativeDrawReplayBlendFactor::InverseBlendFactor;
        const auto pipeline         = CreateNativePlumeGraphicsPipeline(*gpu.device, layout.get(), vertex.get(), pixel.get(), desc);
        if (caps.sampleMaskSupported && caps.dynamicBlendConstants)
        {
            REQUIRE(pipeline.object);
            CHECK(pipeline.refusal == nullptr);
            CHECK(gpu.Valid(*pipeline.object));
        }
        else
        {
            CHECK(!pipeline.object);
            REQUIRE(pipeline.refusal != nullptr);
        }
        UNSCOPED_INFO("the same pipeline with a full mask and a plain blend needs neither feature");
        auto plain               = BasicPipeline();
        plain.sampleCount        = 4;
        plain.rasterSampleMask   = 0xF;
        const auto plainPipeline = CreateNativePlumeGraphicsPipeline(*gpu.device, layout.get(), vertex.get(), pixel.get(), plain);
        REQUIRE(plainPipeline.object);
        CHECK(gpu.Valid(*plainPipeline.object));

        UNSCOPED_INFO("a castable guest-word texture and its views are created or refused by name");
        const auto guest = CreateNativePlumeTexture(*gpu.device, GuestWordTexture());
        if (caps.castableFormats)
        {
            REQUIRE(guest.object);
            if (vulkan)
                CHECK(vkb::NativeValid(guest.object.get()));
            for (const auto format : { NativeTextureFormat::R32Uint, NativeTextureFormat::Rgba8, NativeTextureFormat::Rgb10a2, NativeTextureFormat::Rg16Float })
            {
                auto view = CreateNativePlumeCastView(*gpu.device, *guest.object, GuestWordTexture(), format, NativePlumeViewKind::Array);
                REQUIRE(view.object);
                if (vulkan)
                    CHECK(vkb::NativeValid(view.object.get()));
            }
        }
        else
        {
            CHECK(!guest.object);
            REQUIRE(guest.refusal != nullptr);
            CHECK(std::string(guest.refusal) == "castable texture formats");
        }

        UNSCOPED_INFO("the stencil plane of a depth target is viewed or refused by name");
        NativeTextureDesc depthDesc;
        depthDesc.width  = 64;
        depthDesc.height = 64;
        depthDesc.format = NativeTextureFormat::Depth24Stencil8;
        depthDesc.usage  = kNativeTextureDepthTarget | kNativeTextureSampled;
        const auto depth = CreateNativePlumeTexture(*gpu.device, depthDesc);
        REQUIRE(depth.object);
        const auto stencil = CreateNativePlumeStencilView(*gpu.device, *depth.object, gpu.iface->getCapabilities().shaderFormat);
        if (caps.stencilView)
        {
            REQUIRE(stencil.object);
            if (vulkan)
                CHECK(vkb::NativeValid(stencil.object.get()));
        }
        else
        {
            CHECK(!stencil.object);
            REQUIRE(stencil.refusal != nullptr);
            CHECK(std::string(stencil.refusal) == "stencil plane view");
        }
    }
}

#endif
