// The production resources of the Plume frame executor: pool and key rules,
// the pipeline key, and on a real Plume D3D12 device the upload ring, pooled
// textures, tables, pipelines and recorded frames whose pixels are read back.

#include "gpu/d3d12/native_backend_formats.h"
#include "gpu/d3d12/native_gpu_timeline.h"
#include "gpu/plume/native_plume_copy_recorder.h"
#include "gpu/plume/native_plume_frame_resources.h"
#include "gpu/plume/native_plume_recorder.h"

#include "native_plume_backend_probe.h"
#include "native_recording_vulkan_helpers.h"

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace plume;

NativeTextureDesc SampledDesc(std::uint32_t size, NativeTextureFormat format = NativeTextureFormat::Rgba8, std::uint16_t slices = 1)
{
    NativeTextureDesc desc;
    desc.width     = size;
    desc.height    = size;
    desc.arraySize = slices;
    desc.format    = format;
    desc.usage     = kNativeTextureSampled | kNativeTextureCopyDest;
    return desc;
}

NativeTextureDesc ColorDesc(std::uint32_t size)
{
    NativeTextureDesc desc;
    desc.width         = size;
    desc.height        = size;
    desc.format        = NativeTextureFormat::Rgba8;
    desc.usage         = kNativeTextureColorTarget | kNativeTextureCopySource;
    desc.initialUse    = NativeTextureInitialUse::ColorTarget;
    desc.hasClearColor = true;
    desc.clearColor    = { 0.0F, 0.0F, 0.0F, 0.0F };
    return desc;
}

constexpr std::array<std::uint8_t, 8> kVertexBytes{ 1, 2, 3, 4, 5, 6, 7, 8 };
constexpr std::array<std::uint8_t, 8> kPixelBytes{ 9, 10, 11, 12, 13, 14, 15, 16 };

NativeGraphicsPipelineDesc BaseDesc()
{
    NativeGraphicsPipelineDesc desc;
    desc.vertexShader      = kVertexBytes;
    desc.pixelShader       = kPixelBytes;
    desc.textureCount      = 1;
    desc.renderTargetCount = 1;
    desc.targetFormats[0]  = NativeDrawReplayTargetFormat::Rgba8;
    return desc;
}

} // namespace

TEST_CASE("native_plume_frame_resources_keys", "[ctest][native-plume-frame-resources]")
{
    UNSCOPED_INFO("a pooled texture serves every request of its shape whatever its first use");
    NativeTextureDesc base     = SampledDesc(64);
    NativeTextureDesc otherUse = base;
    otherUse.initialUse        = NativeTextureInitialUse::ColorTarget;
    CHECK(NativePlumeTextureKey::Of(base) == NativePlumeTextureKey::Of(otherUse));

    const std::vector<std::pair<const char*, std::function<void(NativeTextureDesc&)>>> changes{
        { "width", [](NativeTextureDesc& d)
          {
              d.width = 65;
          } },
        { "height", [](NativeTextureDesc& d)
          {
              d.height = 65;
          } },
        { "slices", [](NativeTextureDesc& d)
          {
              d.arraySize = 6;
          } },
        { "mips", [](NativeTextureDesc& d)
          {
              d.mipLevels = 3;
          } },
        { "samples", [](NativeTextureDesc& d)
          {
              d.sampleCount = 4;
          } },
        { "format", [](NativeTextureDesc& d)
          {
              d.format = NativeTextureFormat::R32Uint;
          } },
        { "usage", [](NativeTextureDesc& d)
          {
              d.usage = kNativeTextureColorTarget;
          } },
        { "castable", [](NativeTextureDesc& d)
          {
              d.castable = true;
          } },
        { "alignment", [](NativeTextureDesc& d)
          {
              d.alignment = 65536;
          } },
        { "clear", [](NativeTextureDesc& d)
          {
              d.hasClearColor = true;
          } },
    };
    for (const auto& [name, change] : changes)
    {
        NativeTextureDesc changed = base;
        change(changed);
        UNSCOPED_INFO("a different " << name << " is a different pool key");
        CHECK(!(NativePlumeTextureKey::Of(base) == NativePlumeTextureKey::Of(changed)));
    }
    NativeTextureDesc clearA = ColorDesc(8), clearB = ColorDesc(8);
    clearB.clearColor[2] = 1.0F;
    UNSCOPED_INFO("a different clear color is a different pool key");
    CHECK(!(NativePlumeTextureKey::Of(clearA) == NativePlumeTextureKey::Of(clearB)));
    clearB.hasClearColor = false;
    clearA.hasClearColor = false;
    UNSCOPED_INFO("a clear color that is not used does not split the pool");
    CHECK(NativePlumeTextureKey::Of(clearA) == NativePlumeTextureKey::Of(clearB));

    UNSCOPED_INFO("the idle estimate counts whole blocks of every mip, slice and sample");
    CHECK(NativePlumeTextureBytes(SampledDesc(64)) == 64 * 64 * 4);
    NativeTextureDesc bc1 = SampledDesc(5, NativeTextureFormat::Bc1);
    bc1.mipLevels         = 3;
    CHECK(NativePlumeTextureBytes(bc1) == 32 + 8 + 8);
    bc1.arraySize = 6;
    CHECK(NativePlumeTextureBytes(bc1) == 6 * (32 + 8 + 8));
    NativeTextureDesc multisampled = ColorDesc(16);
    multisampled.sampleCount       = 4;
    CHECK(NativePlumeTextureBytes(multisampled) == 16 * 16 * 4 * 4);
}

TEST_CASE("native_plume_frame_resources_pipeline_key", "[ctest][native-plume-frame-resources]")
{
    const auto base = NativePlumePipelineKey(BaseDesc());
    CHECK(base == NativePlumePipelineKey(BaseDesc()));

    static const std::array<std::uint8_t, 8> otherVertex{ 1, 2, 3, 4, 5, 6, 7, 9 };
    static const std::array<std::uint8_t, 8> otherPixel{ 9, 10, 11, 12, 13, 14, 15, 17 };
    // Every field the pipeline reads must change the key.
    const std::vector<std::pair<const char*, std::function<void(NativeGraphicsPipelineDesc&)>>> changes{
        { "vertex shader", [](auto& d)
          {
              d.vertexShader = otherVertex;
          } },
        { "pixel shader", [](auto& d)
          {
              d.pixelShader = otherPixel;
          } },
        { "no pixel stage", [](auto& d)
          {
              d.noPixelStage = true;
          } },
        { "attributes", [](auto& d)
          {
              d.vertexAttributeCount = 3;
          } },
        { "textures", [](auto& d)
          {
              d.textureCount = 2;
          } },
        { "samples", [](auto& d)
          {
              d.sampleCount = 4;
          } },
        { "raster mask", [](auto& d)
          {
              d.rasterSampleMask = 1;
          } },
        { "cull", [](auto& d)
          {
              d.cull = 2;
          } },
        { "winding", [](auto& d)
          {
              d.frontCounterClockwise = true;
          } },
        { "depth clip", [](auto& d)
          {
              d.depthClip = false;
          } },
        { "multisample raster", [](auto& d)
          {
              d.multisampleRaster = true;
          } },
        { "depth test", [](auto& d)
          {
              d.depthEnabled = true;
          } },
        { "depth write", [](auto& d)
          {
              d.depthWriteEnabled = true;
          } },
        { "depth compare", [](auto& d)
          {
              d.depthCompare = 4;
          } },
        { "stencil", [](auto& d)
          {
              d.stencilEnabled = true;
          } },
        { "stencil read mask", [](auto& d)
          {
              d.stencilReadMask = 1;
          } },
        { "stencil write mask", [](auto& d)
          {
              d.stencilWriteMask = 1;
          } },
        { "front compare", [](auto& d)
          {
              d.stencilFront.compare = 3;
          } },
        { "front fail", [](auto& d)
          {
              d.stencilFront.fail = 3;
          } },
        { "front depth fail", [](auto& d)
          {
              d.stencilFront.depthFail = 3;
          } },
        { "front pass", [](auto& d)
          {
              d.stencilFront.pass = 3;
          } },
        { "back compare", [](auto& d)
          {
              d.stencilBack.compare = 3;
          } },
        { "back fail", [](auto& d)
          {
              d.stencilBack.fail = 3;
          } },
        { "back depth fail", [](auto& d)
          {
              d.stencilBack.depthFail = 3;
          } },
        { "back pass", [](auto& d)
          {
              d.stencilBack.pass = 3;
          } },
        { "depth format", [](auto& d)
          {
              d.depthFormat = NativeDepthFormat::D24S8;
          } },
        { "blend enable", [](auto& d)
          {
              d.blend.enabled = true;
          } },
        { "alpha to coverage", [](auto& d)
          {
              d.blend.alphaToCoverage = true;
          } },
        { "logic op", [](auto& d)
          {
              d.blend.logicOpEnabled = true;
          } },
        { "source color", [](auto& d)
          {
              d.blend.sourceColor = NativeDrawReplayBlendFactor::SourceAlpha;
          } },
        { "destination color", [](auto& d)
          {
              d.blend.destinationColor = NativeDrawReplayBlendFactor::One;
          } },
        { "color op", [](auto& d)
          {
              d.blend.colorOp = NativeDrawReplayBlendOp::Subtract;
          } },
        { "source alpha", [](auto& d)
          {
              d.blend.sourceAlpha = NativeDrawReplayBlendFactor::SourceAlpha;
          } },
        { "destination alpha", [](auto& d)
          {
              d.blend.destinationAlpha = NativeDrawReplayBlendFactor::One;
          } },
        { "alpha op", [](auto& d)
          {
              d.blend.alphaOp = NativeDrawReplayBlendOp::Subtract;
          } },
        { "write mask", [](auto& d)
          {
              d.blend.writeMask = 3;
          } },
        { "extra targets", [](auto& d)
          {
              d.extraTargetCount = 1;
          } },
        { "extra format", [](auto& d)
          {
              d.extraTargets[1].format = NativeDrawReplayTargetFormat::Rgb10a2;
          } },
        { "extra blend", [](auto& d)
          {
              d.extraTargets[2].blend.enabled = true;
          } },
        { "mask unbound", [](auto& d)
          {
              d.maskUnboundTargets = true;
          } },
        { "target count", [](auto& d)
          {
              d.renderTargetCount = 2;
          } },
        { "target format", [](auto& d)
          {
              d.targetFormats[0] = NativeDrawReplayTargetFormat::Rgb10a2;
          } },
        { "second target", [](auto& d)
          {
              d.targetFormats[1] = NativeDrawReplayTargetFormat::Rgba8;
          } },
    };
    for (const auto& [name, change] : changes)
    {
        auto changed = BaseDesc();
        change(changed);
        UNSCOPED_INFO("a different " << name << " is a different pipeline key");
        CHECK(NativePlumePipelineKey(changed) != base);
    }

    UNSCOPED_INFO("a pixel shader that is not bound does not split the key");
    auto noPixel             = BaseDesc();
    noPixel.noPixelStage     = true;
    auto otherNoPixel        = noPixel;
    otherNoPixel.pixelShader = otherPixel;
    CHECK(NativePlumePipelineKey(noPixel) == NativePlumePipelineKey(otherNoPixel));
}

namespace
{

bool CompileShader(const char* source, const char* target, std::vector<std::uint8_t>& bytes)
{
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const auto                       hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", target, 0, 0, &code, &errors);
    UNSCOPED_INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
    if (FAILED(hr))
        return false;
    const auto* data = static_cast<const std::uint8_t*>(code->GetBufferPointer());
    bytes.assign(data, data + code->GetBufferSize());
    return true;
}

struct Rig
{
    std::unique_ptr<RenderInterface>    iface;
    std::unique_ptr<RenderDevice>       device;
    std::unique_ptr<RenderCommandQueue> queue;
    std::uint64_t                       fences = 0;

    void Open()
    {
        iface = CreateD3D12Interface();
        REQUIRE(iface);
        device = iface->createDevice();
        REQUIRE(device);
        queue = device->createCommandQueue(RenderCommandListType::DIRECT);
        REQUIRE(queue);
    }

    // Runs the list and waits; returns the fence value that covers it.
    std::uint64_t Run(const RenderCommandList* list)
    {
        auto fence = device->createCommandFence();
        REQUIRE(fence);
        REQUIRE(queue->executeCommandListsChecked(&list, 1, nullptr, 0, nullptr, 0, fence.get()).status == RenderSubmitStatus::SUBMITTED);
        REQUIRE(queue->waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);
        return ++fences;
    }

    std::unique_ptr<NativePlumeFrameResources> Resources(const NativePlumeFrameResourcesOptions& options)
    {
        auto created = NativePlumeFrameResources::Create(*device, *queue, options);
        REQUIRE(created.object);
        return std::move(created.object);
    }
};

bool deviceOpen(Rig& rig)
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        return false;
    rig.Open();
    return true;
}

// A full-screen triangle and a pixel shader that returns texel (0, 0), as
// HLSL and as the SPIR-V DXC made of the same source.
constexpr const char*            kVertexHlsl  = "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }";
constexpr const char*            kLoadHlsl    = "Texture2D<float4> tex : register(t0, space0); float4 main(float4 position : SV_Position) : SV_Target { return tex.Load(int3(0, 0, 0)); }";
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

const std::vector<std::uint32_t> kLoadSpirv = {
    0x07230203,
    0x00010300,
    0x000e0000,
    0x00000012,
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
    0x00060005,
    0x00000003,
    0x65707974,
    0x2e64322e,
    0x67616d69,
    0x00000065,
    0x00030005,
    0x00000004,
    0x00786574,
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
    0x00040047,
    0x00000004,
    0x00000022,
    0x00000000,
    0x00040047,
    0x00000004,
    0x00000021,
    0x00000000,
    0x00040015,
    0x00000005,
    0x00000020,
    0x00000001,
    0x0004002b,
    0x00000005,
    0x00000006,
    0x00000000,
    0x00030016,
    0x00000007,
    0x00000020,
    0x00090019,
    0x00000003,
    0x00000007,
    0x00000001,
    0x00000002,
    0x00000000,
    0x00000000,
    0x00000001,
    0x00000000,
    0x00040020,
    0x00000008,
    0x00000000,
    0x00000003,
    0x00040017,
    0x00000009,
    0x00000007,
    0x00000004,
    0x00040020,
    0x0000000a,
    0x00000003,
    0x00000009,
    0x00020013,
    0x0000000b,
    0x00030021,
    0x0000000c,
    0x0000000b,
    0x00040017,
    0x0000000d,
    0x00000005,
    0x00000002,
    0x0004003b,
    0x00000008,
    0x00000004,
    0x00000000,
    0x0004003b,
    0x0000000a,
    0x00000002,
    0x00000003,
    0x0005002c,
    0x0000000d,
    0x0000000e,
    0x00000006,
    0x00000006,
    0x00050036,
    0x0000000b,
    0x00000001,
    0x00000000,
    0x0000000c,
    0x000200f8,
    0x0000000f,
    0x0004003d,
    0x00000003,
    0x00000010,
    0x00000004,
    0x0007005f,
    0x00000009,
    0x00000011,
    0x00000010,
    0x0000000e,
    0x00000002,
    0x00000006,
    0x0003003e,
    0x00000002,
    0x00000011,
    0x000100fd,
    0x00010038,
};

constexpr std::uint32_t kSize = 64;

std::vector<std::uint8_t> Pattern(std::uint32_t seed)
{
    std::vector<std::uint8_t> bytes(std::size_t(kSize) * kSize * 4);
    for (std::uint32_t y = 0; y < kSize; ++y)
        for (std::uint32_t x = 0; x < kSize; ++x)
        {
            auto* pixel = &bytes[(std::size_t(y) * kSize + x) * 4];
            pixel[0]    = static_cast<std::uint8_t>(x * 3 + seed);
            pixel[1]    = static_cast<std::uint8_t>(y * 3 + seed * 5);
            pixel[2]    = static_cast<std::uint8_t>(seed * 40);
            pixel[3]    = 255;
        }
    return bytes;
}

std::size_t Mismatches(RenderBuffer& readback, const std::vector<std::uint8_t>& expected)
{
    const auto* bytes = static_cast<const std::uint8_t*>(readback.map());
    REQUIRE(bytes);
    std::size_t wrong = 0;
    for (std::size_t texel = 0; texel < std::size_t(kSize) * kSize; ++texel)
        if (std::memcmp(bytes + texel * 4, expected.data() + texel * 4, 4) != 0)
            ++wrong;
    readback.unmap();
    return wrong;
}

} // namespace

TEST_CASE("native_plume_frame_resources_gpu", "[ctest][native-plume-frame-resources][native_gpu][timeout-180]")
{
    Rig rig;
    if (!deviceOpen(rig))
        SKIP("no D3D12 device is present");

    SECTION("the upload ring wraps, refuses a full ring and reuses what a fence retired")
    {
        NativePlumeFrameResourcesOptions options;
        options.uploadBytes = 4096;
        auto resources      = rig.Resources(options);
        CHECK(resources->UploadCapacity() == 4096);
        UNSCOPED_INFO("the buffer extends past the ring by the 64 KiB a Vulkan constant root descriptor spans");
        CHECK(resources->ArenaBytes() == 4096 + 65536);

        resources->BeginBatch(0);
        const auto a = resources->Allocate(1000, 256);
        const auto b = resources->Allocate(1000, 256);
        REQUIRE((a && b));
        CHECK(a->offset == 0);
        UNSCOPED_INFO("a range starts at the next aligned offset");
        CHECK(b->offset == 1024);
        CHECK(a->buffer == 0);
        CHECK(a->size == 1000);
        resources->EndBatch(1);

        resources->BeginBatch(0);
        const auto c = resources->Allocate(1000, 256);
        const auto d = resources->Allocate(1000, 256);
        REQUIRE((c && d));
        CHECK(c->offset == 2048);
        CHECK(d->offset == 3072);
        UNSCOPED_INFO("a range that does not fit before the end does not wrap while the start is in flight");
        CHECK(!resources->Allocate(1000, 256));
        resources->EndBatch(2);

        UNSCOPED_INFO("a fence that has not completed frees nothing");
        resources->Reclaim(0);
        CHECK(!resources->Allocate(1000, 256));

        resources->BeginBatch(1);
        UNSCOPED_INFO("the first batch retired, so the ring wraps into its space");
        const auto wrapped = resources->Allocate(1000, 256);
        REQUIRE(wrapped);
        CHECK(wrapped->offset == 0);
        const auto after = resources->Allocate(1000, 256);
        REQUIRE(after);
        CHECK(after->offset == 1024);
        CHECK(resources->UploadInUse() == 4096);
        UNSCOPED_INFO("a full ring refuses even a small range");
        CHECK(!resources->Allocate(1, 1));
        CHECK(resources->FlushUploads());

        UNSCOPED_INFO("an abandoned batch gives its ranges back");
        resources->AbandonBatch();
        CHECK(resources->UploadInUse() == 2048);
        UNSCOPED_INFO("an empty ring restarts at its start, so a range of the whole arena fits");
        resources->Reclaim(2);
        CHECK(resources->UploadInUse() == 0);
        resources->BeginBatch(2);
        const auto whole = resources->Allocate(4096, 256);
        REQUIRE(whole);
        CHECK(whole->offset == 0);
        CHECK(!resources->Allocate(1, 1));

        UNSCOPED_INFO("a range larger than the arena, or an alignment that is not a power of two, never fits");
        resources->AbandonBatch();
        CHECK(!resources->Allocate(4097, 1));
        CHECK(!resources->Allocate(16, 0));
        CHECK(!resources->Allocate(16, 48));
    }

    SECTION("no range leaves room for a constant range to leave the buffer")
    {
        NativePlumeFrameResourcesOptions options;
        options.uploadBytes = 4096;
        auto resources      = rig.Resources(options);
        resources->BeginBatch(0);
        std::uint64_t highest = 0;
        while (const auto range = resources->Allocate(300, 256))
            highest = std::max(highest, range->offset);
        CHECK(highest + 65536 <= resources->ArenaBytes());
        resources->AbandonBatch();
    }

    SECTION("the flush covers whole atoms inside the batch's own span, in exact ranges")
    {
        using Range = std::pair<std::uint64_t, std::uint64_t>;
        NativePlumeFrameResourcesOptions options;
        options.uploadBytes          = 4096;
        auto               resources = rig.Resources(options);
        std::vector<Range> flushes;
        resources->SetFlushObserver(
            [&](std::uint64_t offset, std::uint64_t size)
            {
                flushes.emplace_back(offset, size);
            });
        REQUIRE(resources->FlushAtomBytes() == 256);

        UNSCOPED_INFO("a single span ends on the atom after the last byte");
        resources->BeginBatch(0);
        REQUIRE(resources->Allocate(300, 16));
        CHECK(resources->FlushUploads());
        REQUIRE(flushes.size() == 1);
        CHECK(flushes[0] == Range{ 0, 512 });
        UNSCOPED_INFO("nothing new, nothing flushed");
        CHECK(resources->FlushUploads());
        CHECK(flushes.size() == 1);
        UNSCOPED_INFO("a later flush of the same batch starts at the atom of the first unflushed byte");
        REQUIRE(resources->Allocate(300, 16));
        CHECK(resources->FlushUploads());
        REQUIRE(flushes.size() == 2);
        CHECK(flushes[1] == Range{ 256, 512 });
        resources->EndBatch(1);

        UNSCOPED_INFO("the next batch starts on an atom boundary, so its flush leaves the earlier batch's atoms alone");
        resources->BeginBatch(0);
        const auto next = resources->Allocate(100, 16);
        REQUIRE(next);
        CHECK(next->offset == 768);
        CHECK(resources->FlushUploads());
        REQUIRE(flushes.size() == 3);
        CHECK(flushes[2] == Range{ 768, 256 });
        resources->EndBatch(2);

        UNSCOPED_INFO("a pending span that wraps the ring end is flushed in two pieces");
        resources->Reclaim(2);
        resources->BeginBatch(2);
        REQUIRE(resources->Allocate(3000, 16));
        resources->EndBatch(3);
        resources->BeginBatch(2);
        REQUIRE(resources->Allocate(500, 16));
        resources->EndBatch(4);
        resources->Reclaim(3);
        resources->BeginBatch(3);
        const auto wrapped = resources->Allocate(1000, 16);
        REQUIRE(wrapped);
        CHECK(wrapped->offset == 0);
        flushes.clear();
        CHECK(resources->FlushUploads());
        REQUIRE(flushes.size() == 2);
        CHECK(flushes[0] == Range{ 3584, 512 });
        CHECK(flushes[1] == Range{ 0, 1024 });
        resources->AbandonBatch();
    }

    SECTION("a batch that fills the ring flushes the whole ring, and a flush repeats after an abandon")
    {
        using Range = std::pair<std::uint64_t, std::uint64_t>;
        NativePlumeFrameResourcesOptions options;
        options.uploadBytes          = 4096;
        auto               resources = rig.Resources(options);
        std::vector<Range> flushes;
        resources->SetFlushObserver(
            [&](std::uint64_t offset, std::uint64_t size)
            {
                flushes.emplace_back(offset, size);
            });
        resources->BeginBatch(0);
        REQUIRE(resources->Allocate(4096, 16));
        CHECK(resources->FlushUploads());
        REQUIRE(flushes.size() == 1);
        CHECK(flushes[0] == Range{ 0, 4096 });
        resources->AbandonBatch();

        flushes.clear();
        resources->BeginBatch(0);
        REQUIRE(resources->Allocate(100, 16));
        CHECK(resources->FlushUploads());
        resources->AbandonBatch();
        resources->BeginBatch(0);
        const auto again = resources->Allocate(100, 16);
        REQUIRE(again);
        CHECK(again->offset == 0);
        UNSCOPED_INFO("the abandoned batch's bytes were rewritten, so they flush again");
        CHECK(resources->FlushUploads());
        REQUIRE(flushes.size() == 2);
        CHECK(flushes[0] == Range{ 0, 256 });
        CHECK(flushes[1] == Range{ 0, 256 });
        resources->AbandonBatch();
    }

    SECTION("the flush atom is an option, rounds the capacity down and must be a power of two")
    {
        using Range = std::pair<std::uint64_t, std::uint64_t>;
        NativePlumeFrameResourcesOptions options;
        options.uploadBytes          = 4096 + 10;
        options.flushAtomBytes       = 64;
        auto               resources = rig.Resources(options);
        std::vector<Range> flushes;
        resources->SetFlushObserver(
            [&](std::uint64_t offset, std::uint64_t size)
            {
                flushes.emplace_back(offset, size);
            });
        CHECK(resources->FlushAtomBytes() == 64);
        CHECK(resources->UploadCapacity() == 4096);
        resources->BeginBatch(0);
        REQUIRE(resources->Allocate(100, 16));
        CHECK(resources->FlushUploads());
        resources->EndBatch(1);
        resources->BeginBatch(0);
        const auto second = resources->Allocate(10, 1);
        REQUIRE(second);
        CHECK(second->offset == 128);
        CHECK(resources->FlushUploads());
        REQUIRE(flushes.size() == 2);
        CHECK(flushes[0] == Range{ 0, 128 });
        CHECK(flushes[1] == Range{ 128, 64 });
        resources->AbandonBatch();

        options.flushAtomBytes = 48;
        auto created           = NativePlumeFrameResources::Create(*rig.device, *rig.queue, options);
        CHECK(!created.object);
        REQUIRE(created.refusal != nullptr);
        CHECK(std::string(created.refusal) == "flush atom size");
        options.flushAtomBytes = 0;
        options.uploadBytes    = 100;
        created                = NativePlumeFrameResources::Create(*rig.device, *rig.queue, options);
        CHECK(!created.object);
        REQUIRE(created.refusal != nullptr);
        CHECK(std::string(created.refusal) == "upload arena size");
    }

    SECTION("a lost timeline reuses nothing, refuses textures and ends the resources without freeing what the GPU may read")
    {
        auto                    resources = rig.Resources({});
        const NativeTextureDesc desc      = SampledDesc(64);
        auto                    texture   = resources->TakeTexture(desc, 0);
        REQUIRE(texture.texture);
        REQUIRE(resources->ReturnTexture(desc, texture.texture, 5));
        resources->BeginBatch(0);
        NativeDrawReplaySampler sampler;
        REQUIRE(resources->AddSamplerTable(std::array{ sampler }).id == 0);
        resources->EndBatch(6);
        CHECK(resources->BatchesInFlight() == 1);
        CHECK(!resources->Lost());

        UNSCOPED_INFO("a lost value is not a completed fence");
        resources->Reclaim(kNativeGpuTimelineLost);
        CHECK(resources->Lost());
        CHECK(resources->BatchesInFlight() == 1);
        const auto lost = resources->TakeTexture(desc, kNativeGpuTimelineLost);
        CHECK(!lost.texture);
        REQUIRE(lost.refusal != nullptr);
        CHECK(std::string(lost.refusal) == "device lost");
        UNSCOPED_INFO("the pooled texture is not handed out even for a later completed value");
        CHECK(!resources->TakeTexture(desc, 100).texture);
        CHECK(resources->TexturePool().Stats().hits == 0);
        CHECK(resources->TexturePool().HeldCount() == 1);
        resources->Reclaim(100);
        CHECK(resources->BatchesInFlight() == 1);
        resources->BeginBatch(kNativeGpuTimelineLost);
        CHECK(!resources->Allocate(16, 16));
        UNSCOPED_INFO("a set the batch needs is created new, never taken from the free list");
        const auto created = resources->Stats().descriptorSetsCreated;
        REQUIRE(resources->AddSamplerTable(std::array{ sampler }).id == 0);
        CHECK(resources->Stats().descriptorSetsCreated == created + 1);
        CHECK(resources->Stats().descriptorSetsReused == 0);
        resources->AbandonBatch();
    }

    SECTION("a lost value passed to any call that takes a timeline value marks the resources lost")
    {
        {
            auto resources = rig.Resources({});
            resources->BeginBatch(kNativeGpuTimelineLost);
            CHECK(resources->Lost());
            resources->AbandonBatch();
        }
        {
            UNSCOPED_INFO("a batch ended with a lost value is kept, never released");
            auto resources = rig.Resources({});
            resources->BeginBatch(0);
            REQUIRE(resources->AddSamplerTable(std::array{ NativeDrawReplaySampler{} }).id == 0);
            resources->EndBatch(kNativeGpuTimelineLost);
            CHECK(resources->Lost());
            CHECK(resources->BatchesInFlight() == 1);
            resources->Reclaim(1000);
            CHECK(resources->BatchesInFlight() == 1);
        }
        {
            UNSCOPED_INFO("a texture fenced with a lost value is held and never handed out");
            auto                    resources = rig.Resources({});
            const NativeTextureDesc desc      = SampledDesc(64);
            auto                    texture   = resources->TakeTexture(desc, 0);
            REQUIRE(texture.texture);
            CHECK(resources->ReturnTexture(desc, texture.texture, kNativeGpuTimelineLost));
            CHECK(resources->Lost());
            CHECK(resources->TexturePool().HeldCount() == 1);
            CHECK(!resources->TakeTexture(desc, 1000).texture);
        }
        {
            UNSCOPED_INFO("an open batch a failed submission may have queued is kept when the value is lost");
            auto resources = rig.Resources({});
            resources->BeginBatch(0);
            REQUIRE(resources->AddSamplerTable(std::array{ NativeDrawReplaySampler{} }).id == 0);
            resources->BeginBatch(kNativeGpuTimelineLost);
            CHECK(resources->Lost());
            CHECK(resources->BatchesInFlight() == 1);
            resources->AbandonBatch();
            CHECK(resources->BatchesInFlight() == 2);
        }
    }

    SECTION("the arena is the buffer of upload zero and a registered buffer answers to its id")
    {
        auto        resources = rig.Resources({});
        const auto* arena     = resources->Upload(0);
        REQUIRE(arena);
        CHECK(resources->Upload(1) == nullptr);
        auto other = rig.device->createBuffer(RenderBufferDesc::UploadBuffer(256));
        REQUIRE(other);
        resources->RegisterUpload(1, other.get());
        CHECK(resources->Upload(1) == other.get());
        UNSCOPED_INFO("id zero is the arena");
        CHECK(resources->Upload(0) == arena);
        resources->RegisterUpload(1, nullptr);
        CHECK(resources->Upload(1) == nullptr);

        resources->BeginBatch(0);
        const auto range = resources->Allocate(16, 16);
        REQUIRE(range);
        std::memset(resources->Data(*range), 0xAB, 16);
        CHECK(resources->Data(*range)[15] == 0xAB);
        resources->AbandonBatch();
    }

    SECTION("textures come from a fenced pool, and the destroy count follows pool evictions")
    {
        NativePlumeFrameResourcesOptions options;
        options.textureIdleFrames         = 2;
        auto                    resources = rig.Resources(options);
        const NativeTextureDesc desc      = SampledDesc(64);

        auto first = resources->TakeTexture(desc, 0);
        REQUIRE(first.texture);
        CHECK(first.fresh);
        CHECK(first.refusal == nullptr);
        auto* const address = first.texture.get();
        REQUIRE(resources->ReturnTexture(desc, first.texture, 5));
        CHECK(!first.texture);

        UNSCOPED_INFO("a texture is reused only once its fence completed");
        auto early = resources->TakeTexture(desc, 4);
        REQUIRE(early.texture);
        CHECK(early.fresh);
        CHECK(early.texture.get() != address);
        auto reused = resources->TakeTexture(desc, 5);
        REQUIRE(reused.texture);
        CHECK(!reused.fresh);
        CHECK(reused.texture.get() == address);
        CHECK(resources->TexturePool().Stats().hits == 1);
        CHECK(resources->TexturesDestroyed() == 0);

        UNSCOPED_INFO("a second idle texture is kept beside the first, whatever the bytes held");
        REQUIRE(resources->ReturnTexture(desc, reused.texture, 0));
        resources->EndFrame(0);
        REQUIRE(resources->ReturnTexture(desc, early.texture, 0));
        CHECK(resources->TexturesDestroyed() == 0);
        CHECK(resources->TexturePool().Stats().evictions == 0);

        UNSCOPED_INFO("a texture idle for more frames than the limit is destroyed, and one idle for as many is kept");
        resources->EndFrame(0);
        CHECK(resources->TexturesDestroyed() == 0);
        resources->EndFrame(0);
        CHECK(resources->TexturesDestroyed() == 1);
        CHECK(resources->TexturePool().Stats().evictions == 1);
        CHECK(resources->TexturePool().Stats().ageEvictions == 1);

        UNSCOPED_INFO("a request the device cannot express is refused by name");
        NativeTextureDesc bad = ColorDesc(8);
        bad.mipLevels         = 2;
        const auto refused    = resources->TakeTexture(bad, 0);
        CHECK(!refused.texture);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "render target array or mip chain");
    }

    SECTION("a retired texture leaves by age with no take, and a tick reclaims before it sweeps")
    {
        NativePlumeFrameResourcesOptions options;
        options.textureIdleFrames         = 2;
        auto                    resources = rig.Resources(options);
        const NativeTextureDesc desc      = SampledDesc(64);

        auto texture = resources->TakeTexture(desc, 0);
        REQUIRE(texture.texture);
        REQUIRE(resources->ReturnTexture(desc, texture.texture, 5));
        resources->EndFrame(4);
        resources->EndFrame(4);
        resources->EndFrame(4);
        UNSCOPED_INFO("a texture whose fence has not completed is not idle, so it does not age");
        CHECK(resources->TexturesDestroyed() == 0);
        resources->EndFrame(5);
        UNSCOPED_INFO("a tick moves the completed texture to the idle set with its last-use frame and destroys it, with no take");
        CHECK(resources->TexturesDestroyed() == 1);
        CHECK(resources->TexturePool().Stats().ageEvictions == 1);
    }

    SECTION("a pooled texture goes back at the count it left with, and attachments are pooled apart")
    {
        auto                    resources = rig.Resources({});
        const NativeTextureDesc desc      = SampledDesc(1);
        constexpr std::uint64_t kGranule  = 64 * 1024;

        UNSCOPED_INFO("a pool hit reports the count the pool held it at, and a new texture none");
        auto created = resources->TakeTexture(desc, 0);
        REQUIRE(created.texture);
        CHECK(created.bytes == 0);
        REQUIRE(resources->ReturnTexture(desc, created.texture, 0, kGranule));
        CHECK(resources->TexturePool().Stats().idleBytes == kGranule);
        auto reused = resources->TakeTexture(desc, 0);
        REQUIRE(reused.texture);
        CHECK(reused.bytes == kGranule);
        CHECK(resources->TexturePool().Stats().idleBytes == 0);
        REQUIRE(resources->ReturnTexture(desc, reused.texture, 0, reused.bytes));
        CHECK(resources->TexturePool().Stats().idleBytes == kGranule);

        UNSCOPED_INFO("a frame attachment is pooled apart from the textures the byte bound counts");
        NativeTextureDesc attachment = SampledDesc(8);
        attachment.usage             = kNativeTextureColorTarget;
        CHECK(NativePlumeFrameResources::IsAttachment(attachment));
        CHECK(!NativePlumeFrameResources::IsAttachment(desc));
        auto target = resources->TakeTexture(attachment, 0);
        REQUIRE(target.texture);
        REQUIRE(resources->ReturnTexture(attachment, target.texture, 0));
        CHECK(resources->TexturePool().Stats().idleBytes == kGranule);
        auto again = resources->TakeTexture(attachment, 0);
        REQUIRE(again.texture);
        CHECK(!again.fresh);
        CHECK(resources->ReturnTexture(attachment, again.texture, 0));
        resources->ReleaseIdleTextures();
        CHECK(resources->TexturePool().Stats().idleBytes == 0);
    }

    SECTION("pipelines are cached by key, shaders by bytes, and refusals are named")
    {
        auto                      resources = rig.Resources({});
        std::vector<std::uint8_t> vertex, pixel, pixel2;
        REQUIRE(CompileShader("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }", "vs_5_1", vertex));
        REQUIRE(CompileShader("float4 main(float4 position : SV_Position) : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }", "ps_5_1", pixel));
        REQUIRE(CompileShader("float4 main(float4 position : SV_Position) : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }", "ps_5_1", pixel2));
        NativeGraphicsPipelineDesc desc;
        desc.vertexShader      = vertex;
        desc.pixelShader       = pixel;
        desc.renderTargetCount = 1;
        desc.targetFormats[0]  = NativeDrawReplayTargetFormat::Rgba8;

        const auto first = resources->AddPipeline(desc);
        REQUIRE(first.id != kNativeRecordNone);
        CHECK(first.refusal == nullptr);
        NativeDrawPlan draw;
        draw.plumePipeline = first.id;
        CHECK(resources->Pipeline(draw) != nullptr);
        const auto again = resources->AddPipeline(desc);
        CHECK(again.id == first.id);
        CHECK(resources->Stats().pipelinesCreated == 1);
        CHECK(resources->Stats().pipelineHits == 1);

        UNSCOPED_INFO("a hit builds no description");
        bool       described = false;
        const auto key       = NativePlumePipelineKey(desc);
        const auto hit       = resources->AddPipeline(key,
                                                      [&]
                                                      {
                                                    described = true;
                                                    return desc;
                                                      });
        CHECK(hit.id == first.id);
        CHECK(!described);

        UNSCOPED_INFO("a different pixel shader is another pipeline over the shared vertex shader");
        auto changed        = desc;
        changed.pixelShader = pixel2;
        const auto second   = resources->AddPipeline(changed);
        REQUIRE(second.id != kNativeRecordNone);
        CHECK(second.id != first.id);
        CHECK(resources->Stats().shadersCreated == 3);
        CHECK(resources->Stats().pipelinesCreated == 2);

        UNSCOPED_INFO("a pipeline with other state gets its own id");
        auto blended            = desc;
        blended.blend.enabled   = true;
        const auto blendedAdded = resources->AddPipeline(blended);
        REQUIRE(blendedAdded.id != kNativeRecordNone);
        CHECK(blendedAdded.id != first.id);

        UNSCOPED_INFO("an id that names no pipeline resolves to none");
        draw.plumePipeline = 999;
        CHECK(resources->Pipeline(draw) == nullptr);
        draw.plumePipeline = kNativeRecordNone;
        CHECK(resources->Pipeline(draw) == nullptr);

        UNSCOPED_INFO("a description without shader bytes is refused by name");
        auto empty         = desc;
        empty.vertexShader = {};
        const auto refused = resources->AddPipeline(empty);
        CHECK(refused.id == kNativeRecordNone);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "pipeline shader bytes");

        UNSCOPED_INFO("layouts are made once per texture count");
        const auto* layout = resources->Layout(2);
        REQUIRE(layout);
        CHECK(resources->Layout(2) == layout);
        CHECK(resources->Layout(0) != layout);
    }
}

TEST_CASE("native_plume_frame_resources_tables_gpu", "[ctest][native-plume-frame-resources][native_gpu][timeout-180]")
{
    Rig rig;
    if (!deviceOpen(rig))
        SKIP("no D3D12 device is present");
    for (const bool fillers : { false, true })
    {
        INFO(std::format("filler views {}", fillers));
        NativePlumeFrameResourcesOptions options;
        options.fillerViews = fillers;
        auto resources      = rig.Resources(options);
        CHECK(resources->HasFillers() == fillers);
        const auto& caps = rig.device->getCapabilities();

        auto plain = resources->TakeTexture(SampledDesc(16), 0);
        auto cube  = resources->TakeTexture(SampledDesc(16, NativeTextureFormat::Rgba8, 6), 0);
        REQUIRE((plain.texture && cube.texture));
        NativePlumeTableSlot plainSlot;
        plainSlot.texture = plain.texture.get();
        plainSlot.desc    = SampledDesc(16);
        NativePlumeTableSlot cubeSlot;
        cubeSlot.texture = cube.texture.get();
        cubeSlot.desc    = SampledDesc(16, NativeTextureFormat::Rgba8, 6);
        cubeSlot.cube    = true;

        resources->BeginBatch(0);
        UNSCOPED_INFO("a plain slot needs no view, a cube slot needs the cube view");
        const auto first = resources->AddTable(std::array{ plainSlot });
        REQUIRE(first.id != kNativeRecordNone);
        CHECK(first.id == 0);
        CHECK(resources->Stats().views == 0);
        const auto second = resources->AddTable(std::array{ plainSlot, cubeSlot });
        REQUIRE(second.id == 1);
        CHECK(resources->Stats().views == 1);
        CHECK(resources->Stats().descriptorSetsCreated == 4);

        NativeDrawPlan draw;
        draw.tableId    = second.id;
        const auto sets = resources->Tables(draw, 1);
        CHECK(sets.views != nullptr);
        CHECK(sets.cubes != nullptr);
        CHECK(sets.views != sets.cubes);
        CHECK(sets.samplers == nullptr);
        draw.tableId = first.id;
        CHECK(resources->Tables(draw, 1).views != sets.views);
        UNSCOPED_INFO("a table or sampler table that was never added resolves to no set");
        draw.tableId = 7;
        CHECK(resources->Tables(draw, 1).views == nullptr);
        draw.tableId        = kNativeRecordNone;
        draw.samplerTableId = 3;
        CHECK(resources->Tables(draw, 1).samplers == nullptr);

        UNSCOPED_INFO("a swizzle makes a view of the plain slot");
        auto swizzled    = plainSlot;
        swizzled.swizzle = { 2, 1, 0, 3 };
        REQUIRE(resources->AddTable(std::array{ swizzled }).id != kNativeRecordNone);
        CHECK(resources->Stats().views == 2);

        UNSCOPED_INFO("every slot the device cannot view as asked is refused by name");
        auto notCube = plainSlot;
        notCube.cube = true;
        auto refused = resources->AddTable(std::array{ notCube });
        CHECK(refused.id == kNativeRecordNone);
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "cube view of a non-cube texture");
        auto uncastable   = plainSlot;
        uncastable.format = NativeTextureFormat::R32Uint;
        refused           = resources->AddTable(std::array{ uncastable });
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "castable view format");
        refused = resources->AddTable({});
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "texture table size");
        auto missing    = plainSlot;
        missing.texture = nullptr;
        refused         = resources->AddTable(std::array{ missing });
        REQUIRE(refused.refusal != nullptr);
        CHECK(std::string(refused.refusal) == "table texture");

        if (caps.castableFormats)
        {
            NativeTextureDesc castDesc = SampledDesc(16, NativeTextureFormat::R32Uint);
            castDesc.castable          = true;
            auto castable              = resources->TakeTexture(castDesc, 0);
            REQUIRE(castable.texture);
            NativePlumeTableSlot castSlot;
            castSlot.texture  = castable.texture.get();
            castSlot.desc     = castDesc;
            const auto before = resources->Stats().views;
            for (const auto format : { NativeTextureFormat::Rgba8, NativeTextureFormat::Rgb10a2, NativeTextureFormat::Rg16Float, NativeTextureFormat::R32Uint })
            {
                castSlot.format = format;
                UNSCOPED_INFO("castable view " << int(format));
                CHECK(resources->AddTable(std::array{ castSlot }).id != kNativeRecordNone);
            }
            UNSCOPED_INFO("only the three casts away from the own format need a view");
            CHECK(resources->Stats().views == before + 3);
            castSlot.format = NativeTextureFormat::Bc1;
            refused         = resources->AddTable(std::array{ castSlot });
            REQUIRE(refused.refusal != nullptr);
            CHECK(std::string(refused.refusal) == "castable view format");
        }
        UNSCOPED_INFO("sampler tables share sampler objects and refuse a border Plume cannot name");
        NativeDrawReplaySampler sampler;
        sampler.minLinear   = true;
        const auto samplers = resources->AddSamplerTable(std::array{ sampler, sampler });
        REQUIRE(samplers.id == 0);
        draw.samplerTableId = samplers.id;
        CHECK(resources->Tables(draw, 1).samplers != nullptr);
        NativeDrawReplaySampler odd;
        odd.border = { 0.5F, 0.0F, 0.5F, 0.0F };
        UNSCOPED_INFO("a border color no address mode reads does not refuse the sampler");
        CHECK(resources->AddSamplerTable(std::array{ odd }).id != kNativeRecordNone);
        odd.address[1]  = 4;
        auto badSampler = resources->AddSamplerTable(std::array{ odd });
        CHECK(badSampler.id == kNativeRecordNone);
        REQUIRE(badSampler.refusal != nullptr);
        CHECK(std::string(badSampler.refusal) == "sampler border color");
        NativeDrawReplaySampler named;
        named.address[0] = 4;
        named.border     = { 0.0F, 0.0F, 0.0F, 1.0F };
        UNSCOPED_INFO("a border Plume names is accepted on a float view");
        CHECK(resources->AddSamplerTable(std::array{ named }).id != kNativeRecordNone);
        UNSCOPED_INFO("the DXIL device takes a border on an integer view");
        CHECK(resources->AddSamplerTable(std::array{ named }, 1).id != kNativeRecordNone);
        NativeDrawReplaySampler mirrored;
        mirrored.address[2]   = 5;
        const auto mirrorOnce = resources->AddSamplerTable(std::array{ mirrored });
        if (caps.samplerMirrorClampToEdge)
            CHECK(mirrorOnce.id != kNativeRecordNone);
        else
        {
            CHECK(mirrorOnce.id == kNativeRecordNone);
            REQUIRE(mirrorOnce.refusal != nullptr);
            CHECK(std::string(mirrorOnce.refusal) == "sampler mirror once address mode");
        }
        badSampler = resources->AddSamplerTable({});
        REQUIRE(badSampler.refusal != nullptr);
        CHECK(std::string(badSampler.refusal) == "sampler table size");
        CHECK(resources->Stats().samplerDescriptors == 2 + 1 + 1 + 1 + (caps.samplerMirrorClampToEdge ? 1 : 0));

        UNSCOPED_INFO("a table written in one batch is released with its fence, and its sets are reused");
        const auto created = resources->Stats().descriptorSetsCreated;
        resources->EndBatch(3);
        CHECK(resources->BatchesInFlight() == 1);
        resources->BeginBatch(2);
        CHECK(resources->BatchesInFlight() == 1);
        draw.tableId = 0;
        CHECK(resources->Tables(draw, 2).views == nullptr);
        UNSCOPED_INFO("a table added while the earlier batch is in flight gets sets of its own");
        const auto reusedBefore = resources->Stats().descriptorSetsReused;
        const auto createdNow   = resources->Stats().descriptorSetsCreated;
        REQUIRE(resources->AddTable(std::array{ plainSlot }).id == 0);
        REQUIRE(resources->AddSamplerTable(std::array{ NativeDrawReplaySampler{} }).id == 0);
        CHECK(resources->Stats().descriptorSetsCreated == createdNow + 3);
        CHECK(resources->Stats().descriptorSetsReused == reusedBefore);
        resources->AbandonBatch();
        resources->BeginBatch(3);
        CHECK(resources->BatchesInFlight() == 0);
        REQUIRE(resources->AddTable(std::array{ plainSlot, cubeSlot }).id == 0);
        CHECK(resources->Stats().descriptorSetsCreated == created + 3);
        CHECK(resources->Stats().descriptorSetsReused >= 2);
        resources->AbandonBatch();
    }
}

TEST_CASE("native_plume_frame_resources_frames_gpu", "[ctest][native-plume-frame-resources][native_gpu][timeout-180]")
{
    Rig rig;
    if (!deviceOpen(rig))
        SKIP("no D3D12 device is present");

    std::vector<std::uint8_t> vertex, pixel;
    REQUIRE(CompileShader("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }", "vs_5_1", vertex));
    REQUIRE(CompileShader("Texture2D<float4> source : register(t0, space0); float4 main(float4 position : SV_Position) : SV_Target { return source.Load(int3(int2(position.xy), 0)); }", "ps_5_1", pixel));
    NativeGraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader      = vertex;
    pipelineDesc.pixelShader       = pixel;
    pipelineDesc.textureCount      = 1;
    pipelineDesc.renderTargetCount = 1;
    pipelineDesc.targetFormats[0]  = NativeDrawReplayTargetFormat::Rgba8;

    auto readback = rig.device->createBuffer(RenderBufferDesc::ReadbackBuffer(std::uint64_t(kSize) * kSize * 4));
    REQUIRE(readback);

    for (const bool fillers : { false, true })
    {
        INFO(std::format("filler views {}", fillers));
        NativePlumeFrameResourcesOptions options;
        options.fillerViews                   = fillers;
        auto                    resources     = rig.Resources(options);
        const NativeTextureDesc sourceDesc    = SampledDesc(kSize);
        const NativeTextureDesc colorDesc     = ColorDesc(kSize);
        std::uint64_t           completed     = 0;
        RenderTexture*          sourceAddress = nullptr;
        RenderTexture*          colorAddress  = nullptr;

        // Each frame draws a texture uploaded through the arena onto a pooled
        // target; later frames run over everything the earlier ones released.
        for (std::uint32_t frame = 1; frame <= 3; ++frame)
        {
            INFO(std::format("frame {}", frame));
            resources->BeginBatch(completed);
            auto source = resources->TakeTexture(sourceDesc, completed);
            auto color  = resources->TakeTexture(colorDesc, completed);
            REQUIRE((source.texture && color.texture));
            if (frame == 1)
            {
                CHECK((source.fresh && color.fresh));
                sourceAddress = source.texture.get();
                colorAddress  = color.texture.get();
            }
            else
            {
                UNSCOPED_INFO("the textures of the completed frame are reused");
                CHECK((!source.fresh && !color.fresh));
                CHECK(source.texture.get() == sourceAddress);
                CHECK(color.texture.get() == colorAddress);
            }

            const auto target = resources->AddTarget({ 1, { color.texture.get() }, nullptr });
            REQUIRE(target.id == 0);
            NativePlumeTableSlot slot;
            slot.texture        = source.texture.get();
            slot.desc           = sourceDesc;
            const auto table    = resources->AddTable(std::array{ slot });
            const auto sampled  = resources->AddSamplerTable(std::array{ NativeDrawReplaySampler{} });
            const auto pipeline = resources->AddPipeline(pipelineDesc);
            REQUIRE((table.id == 0 && sampled.id == 0 && pipeline.id != kNativeRecordNone));
            if (frame > 1)
                CHECK(resources->Stats().pipelineHits == frame - 1);

            const auto pattern = Pattern(frame);
            const auto range   = resources->Allocate(pattern.size(), 512);
            REQUIRE(range);
            std::memcpy(resources->Data(*range), pattern.data(), pattern.size());

            NativeDrawPlan draw;
            draw.indexed        = false;
            draw.textureCount   = 1;
            draw.tableId        = table.id;
            draw.samplerTableId = sampled.id;
            draw.plumePipeline  = pipeline.id;
            draw.target         = target.id;
            draw.viewport       = { 0.0F, 0.0F, float(kSize), float(kSize), 0.0F, 1.0F };
            draw.scissor        = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };

            NativePlumeCallCounts    counts{};
            NativePlumeFrameRecorder recorder(*resources, rig.queue->createCommandList());
            recorder.SetCallCounts(&counts);
            NativePlumeCopyRecorder copies(recorder.CommandList());
            const NativeBufferRef   arena{ const_cast<RenderBuffer*>(resources->Upload(0)) };
            recorder.Begin();
            copies.TransitionTexture({ source.texture.get() }, NativeTextureUse::Common, NativeTextureUse::CopyDestination);
            copies.CopyBufferToTexture({ { source.texture.get() }, arena, { range->offset, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
            copies.TransitionTexture({ source.texture.get() }, NativeTextureUse::CopyDestination, NativeTextureUse::ShaderRead);
            recorder.Transition(draw.target, true, false);
            recorder.BindTarget(draw.target, false);
            recorder.SetViewport(draw.viewport);
            recorder.SetScissor(draw.scissor);
            recorder.SetLayout(draw.textureCount);
            recorder.SetPipeline(draw);
            recorder.SetTables(draw);
            recorder.Draw(draw);
            copies.TransitionTexture({ color.texture.get() }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
            copies.CopyTextureToBuffer({ { color.texture.get() }, { readback.get() }, { 0, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
            recorder.End();
            CHECK(counts[static_cast<std::size_t>(NativePlumeCall::DrawInstanced)] == 1);
            CHECK(counts[static_cast<std::size_t>(NativePlumeCall::SetGraphicsDescriptorSet)] == 3);

            const auto fence = rig.Run(recorder.List());
            resources->EndBatch(fence);
            REQUIRE(resources->ReturnTexture(sourceDesc, source.texture, fence));
            REQUIRE(resources->ReturnTexture(colorDesc, color.texture, fence));
            completed = fence;

            UNSCOPED_INFO("the target shows the uploaded texture, which went through the arena, a table, a sampler table and a pooled pipeline");
            CHECK(Mismatches(*readback, pattern) == 0);
        }
        const auto stats = resources->Stats();
        UNSCOPED_INFO("later frames reuse the descriptor sets of the earlier ones");
        CHECK(stats.descriptorSetsCreated == 3);
        CHECK(stats.descriptorSetsReused == 6);
        CHECK(stats.pipelinesCreated == 1);
        CHECK(resources->TexturePool().Stats().hits + resources->AttachmentPool().Stats().hits == 4);
        resources->Reclaim(completed);
        CHECK(resources->UploadInUse() == 0);
    }
}

TEST_CASE("native_plume_frame_resources_clears_gpu", "[ctest][native-plume-frame-resources][native_gpu][timeout-180]")
{
    Rig rig;
    if (!deviceOpen(rig))
        SKIP("no D3D12 device is present");

    constexpr std::uint32_t kTargets  = 4;
    auto                    resources = rig.Resources({});
    const NativeTextureDesc colorDesc = ColorDesc(kSize);
    NativeTextureDesc       depthDesc;
    depthDesc.width  = kSize;
    depthDesc.height = kSize;
    depthDesc.format = NativeTextureFormat::Depth24Stencil8;
    depthDesc.usage  = kNativeTextureDepthTarget;

    NativePlumeTakenTexture       colors[kTargets];
    std::unique_ptr<RenderBuffer> readbacks[kTargets];
    NativePlumeTargetDesc         targetDesc;
    targetDesc.colorCount = kTargets;
    for (std::uint32_t slot = 0; slot < kTargets; ++slot)
    {
        colors[slot] = resources->TakeTexture(colorDesc, 0);
        REQUIRE(colors[slot].texture);
        targetDesc.color[slot] = colors[slot].texture.get();
        readbacks[slot]        = rig.device->createBuffer(RenderBufferDesc::ReadbackBuffer(std::uint64_t(kSize) * kSize * 4));
        REQUIRE(readbacks[slot]);
    }
    auto depth = resources->TakeTexture(depthDesc, 0);
    REQUIRE(depth.texture);

    std::uint64_t completed = 0;
    // The masked slots clear to magenta over a black clear of all four.
    for (const std::uint8_t mask : { std::uint8_t(0b0010), std::uint8_t(0b0101), std::uint8_t(0b1111) })
    {
        resources->BeginBatch(completed);
        const auto target = resources->AddTarget(targetDesc);
        UNSCOPED_INFO("ids restart with every batch");
        REQUIRE(target.id == 0);
        NativePlumeFrameRecorder     recorder(*resources, rig.queue->createCommandList());
        NativePlumeCopyRecorder      copies(recorder.CommandList());
        NativeRenderFramePass::Clear black;
        black.color                         = true;
        black.colorTargets                  = 0b1111;
        black.colorValue                    = { 0.0F, 0.0F, 0.0F, 0.0F };
        black.rectangle                     = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
        NativeRenderFramePass::Clear masked = black;
        masked.colorTargets                 = mask;
        masked.colorValue                   = { 1.0F, 0.0F, 1.0F, 1.0F };
        recorder.Begin();
        recorder.Transition(0, true, false);
        recorder.BindTarget(0, false);
        recorder.Clear(0, black);
        recorder.Clear(0, masked);
        for (std::uint32_t slot = 0; slot < kTargets; ++slot)
        {
            copies.TransitionTexture({ colors[slot].texture.get() }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
            copies.CopyTextureToBuffer({ { colors[slot].texture.get() }, { readbacks[slot].get() }, { 0, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
        }
        recorder.End();
        recorder.ResetLayoutCache();
        completed = rig.Run(recorder.List());
        resources->EndBatch(completed);

        for (std::uint32_t slot = 0; slot < kTargets; ++slot)
        {
            const auto* bytes = static_cast<const std::uint8_t*>(readbacks[slot]->map());
            REQUIRE(bytes);
            const bool          cleared = (mask >> slot) & 1;
            const std::uint8_t* pixel   = bytes + (kSize / 2 * kSize + kSize / 2) * 4;
            const bool          magenta = pixel[0] == 255 && pixel[1] == 0 && pixel[2] == 255 && pixel[3] == 255;
            const bool          zero    = pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 0 && pixel[3] == 0;
            readbacks[slot]->unmap();
            UNSCOPED_INFO(std::format("mask {:#06b} slot {}", mask, slot));
            CHECK((cleared ? magenta : zero));
        }
    }

    UNSCOPED_INFO("a target with a depth texture binds the framebuffer that has it");
    resources->BeginBatch(completed);
    NativePlumeTargetDesc withDepth;
    withDepth.colorCount = 1;
    withDepth.color[0]   = colors[0].texture.get();
    withDepth.depth      = depth.texture.get();
    const auto target    = resources->AddTarget(withDepth);
    REQUIRE(target.id == 0);
    const auto& set = resources->Target(0);
    CHECK(set.colorCount == 1);
    CHECK(set.depth == depth.texture.get());
    CHECK(set.framebufferColor != nullptr);
    CHECK(set.framebufferDepth != nullptr);
    CHECK(set.framebufferColor != set.framebufferDepth);
    NativePlumeFrameRecorder     recorder(*resources, rig.queue->createCommandList());
    NativePlumeCopyRecorder      copies(recorder.CommandList());
    NativeRenderFramePass::Clear clear;
    clear.color      = true;
    clear.depth      = true;
    clear.colorValue = { 0.0F, 1.0F, 0.0F, 1.0F };
    clear.rectangle  = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
    recorder.Begin();
    recorder.Transition(0, true, true);
    recorder.BindTarget(0, true);
    recorder.Clear(0, clear);
    copies.TransitionTexture({ colors[0].texture.get() }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
    copies.CopyTextureToBuffer({ { colors[0].texture.get() }, { readbacks[0].get() }, { 0, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
    recorder.End();
    completed = rig.Run(recorder.List());
    resources->EndBatch(completed);
    std::vector<std::uint8_t> green(std::size_t(kSize) * kSize * 4);
    for (std::size_t texel = 0; texel < std::size_t(kSize) * kSize; ++texel)
    {
        green[texel * 4 + 1] = 255;
        green[texel * 4 + 3] = 255;
    }
    CHECK(Mismatches(*readbacks[0], green) == 0);

    UNSCOPED_INFO("targets that are not valid are refused by name");
    resources->BeginBatch(completed);
    NativePlumeTargetDesc none;
    auto                  refused = resources->AddTarget(none);
    REQUIRE(refused.refusal != nullptr);
    CHECK(std::string(refused.refusal) == "target without attachments");
    NativePlumeTargetDesc hole;
    hole.colorCount = 2;
    hole.color[0]   = colors[0].texture.get();
    refused         = resources->AddTarget(hole);
    REQUIRE(refused.refusal != nullptr);
    CHECK(std::string(refused.refusal) == "target color texture");
    NativePlumeTargetDesc many;
    many.colorCount = 5;
    refused         = resources->AddTarget(many);
    REQUIRE(refused.refusal != nullptr);
    CHECK(std::string(refused.refusal) == "target color count");
    resources->AbandonBatch();
    UNSCOPED_INFO("a target outside the open batch resolves to an empty target");
    CHECK(resources->Target(0).colorCount == 0);
}

TEST_CASE("native_plume_frame_resources_cube_array_gpu", "[ctest][native-plume-frame-resources][native_gpu][timeout-180]")
{
    Rig rig;
    if (!deviceOpen(rig))
        SKIP("no D3D12 device is present");

    std::vector<std::uint8_t> vertex, pixel;
    REQUIRE(CompileShader("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }", "vs_5_1", vertex));
    REQUIRE(CompileShader("Texture2DArray<float4> source : register(t0, space0); float4 main(float4 position : SV_Position) : SV_Target { return source.Load(int4(int2(position.xy), 0, 0)); }", "ps_5_1", pixel));
    NativeGraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader      = vertex;
    pipelineDesc.pixelShader       = pixel;
    pipelineDesc.textureCount      = 1;
    pipelineDesc.renderTargetCount = 1;
    pipelineDesc.targetFormats[0]  = NativeDrawReplayTargetFormat::Rgba8;

    auto readback = rig.device->createBuffer(RenderBufferDesc::ReadbackBuffer(std::uint64_t(kSize) * kSize * 4));
    REQUIRE(readback);

    // A cube texture is sampled as a 2D array by a shader that uses the 2D set,
    // so the 2D set must hold the texture, not a filler, whether or not the
    // device needs filler views for the cube set.
    for (const bool fillers : { false, true })
    {
        INFO(std::format("filler views {}", fillers));
        NativePlumeFrameResourcesOptions options;
        options.fillerViews                = fillers;
        auto                    resources  = rig.Resources(options);
        const NativeTextureDesc sourceDesc = SampledDesc(kSize, NativeTextureFormat::Rgba8, 6);
        const NativeTextureDesc colorDesc  = ColorDesc(kSize);

        resources->BeginBatch(0);
        auto source = resources->TakeTexture(sourceDesc, 0);
        auto color  = resources->TakeTexture(colorDesc, 0);
        REQUIRE((source.texture && color.texture));
        const auto           target = resources->AddTarget({ 1, { color.texture.get() }, nullptr });
        NativePlumeTableSlot slot;
        slot.texture        = source.texture.get();
        slot.desc           = sourceDesc;
        slot.cube           = true;
        const auto table    = resources->AddTable(std::array{ slot });
        const auto sampled  = resources->AddSamplerTable(std::array{ NativeDrawReplaySampler{} });
        const auto pipeline = resources->AddPipeline(pipelineDesc);
        REQUIRE((target.id == 0 && table.id == 0 && sampled.id == 0 && pipeline.id != kNativeRecordNone));

        const auto pattern = Pattern(2);
        const auto range   = resources->Allocate(pattern.size(), 512);
        REQUIRE(range);
        std::memcpy(resources->Data(*range), pattern.data(), pattern.size());
        CHECK(resources->FlushUploads());

        NativeDrawPlan draw;
        draw.indexed        = false;
        draw.textureCount   = 1;
        draw.tableId        = table.id;
        draw.samplerTableId = sampled.id;
        draw.plumePipeline  = pipeline.id;
        draw.target         = target.id;
        draw.viewport       = { 0.0F, 0.0F, float(kSize), float(kSize), 0.0F, 1.0F };
        draw.scissor        = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };

        NativePlumeFrameRecorder recorder(*resources, rig.queue->createCommandList());
        NativePlumeCopyRecorder  copies(recorder.CommandList());
        const NativeBufferRef    arena{ const_cast<RenderBuffer*>(resources->Upload(0)) };
        recorder.Begin();
        copies.TransitionTexture({ source.texture.get() }, NativeTextureUse::Common, NativeTextureUse::CopyDestination);
        copies.CopyBufferToTexture({ { source.texture.get() }, arena, { range->offset, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
        copies.TransitionTexture({ source.texture.get() }, NativeTextureUse::CopyDestination, NativeTextureUse::ShaderRead);
        recorder.Transition(draw.target, true, false);
        recorder.BindTarget(draw.target, false);
        recorder.SetViewport(draw.viewport);
        recorder.SetScissor(draw.scissor);
        recorder.SetLayout(draw.textureCount);
        recorder.SetPipeline(draw);
        recorder.SetTables(draw);
        recorder.Draw(draw);
        copies.TransitionTexture({ color.texture.get() }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
        copies.CopyTextureToBuffer({ { color.texture.get() }, { readback.get() }, { 0, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
        recorder.End();

        const auto fence = rig.Run(recorder.List());
        resources->EndBatch(fence);
        UNSCOPED_INFO("the 2D array read of the cube texture shows its first slice");
        CHECK(Mismatches(*readback, pattern) == 0);
        REQUIRE(resources->ReturnTexture(sourceDesc, source.texture, fence));
        REQUIRE(resources->ReturnTexture(colorDesc, color.texture, fence));
        resources->Reclaim(fence);
    }
}

TEST_CASE("native_plume_frame_resources_view_cache_gpu", "[ctest][native-plume-frame-resources][native_gpu][timeout-180]")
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
        Rig rig;
        rig.iface = vulkan ? rerevved::tests::vulkan_bench::CreateInterface() : CreateD3D12Interface();
        REQUIRE(rig.iface);
        rig.device = rig.iface->createDevice();
        REQUIRE(rig.device);
        rig.queue = rig.device->createCommandQueue(RenderCommandListType::DIRECT);
        REQUIRE(rig.queue);
        NativePlumeFrameResourcesOptions options;
        options.shaderFormat = vulkan ? RenderShaderFormat::SPIRV : RenderShaderFormat::DXIL;
        options.viewCache    = true;
        // Declared before the textures, which are destroyed first.
        auto resources = rig.Resources(options);

        const auto plainDesc = SampledDesc(16), cubeDesc = SampledDesc(16, NativeTextureFormat::Rgba8, 6);
        auto       plain = resources->TakeTexture(plainDesc, 0);
        auto       cube  = resources->TakeTexture(cubeDesc, 0);
        REQUIRE((plain.texture && cube.texture));
        NativePlumeTableSlot swizzled;
        swizzled.texture = plain.texture.get();
        swizzled.desc    = plainDesc;
        swizzled.swizzle = { 2, 1, 0, 3 };
        NativePlumeTableSlot cubeSlot;
        cubeSlot.texture = cube.texture.get();
        cubeSlot.desc    = cubeDesc;
        cubeSlot.cube    = true;
        const auto views = [&]
        {
            return resources->Stats().views;
        };
        const auto hits = [&]
        {
            return resources->Stats().viewCacheHits;
        };

        resources->BeginBatch(0);
        REQUIRE(resources->AddTable(std::array{ swizzled }).id != kNativeRecordNone);
        CHECK(views() == 1);
        UNSCOPED_INFO("a second table of the same texture and view takes the kept view");
        REQUIRE(resources->AddTable(std::array{ swizzled, cubeSlot }).id != kNativeRecordNone);
        CHECK(views() == 2);
        CHECK(hits() == 1);
        CHECK(resources->CachedViews() == 2);
        resources->EndBatch(0);

        UNSCOPED_INFO("a later batch takes the views again: nothing was released with the first");
        resources->BeginBatch(0);
        REQUIRE(resources->AddTable(std::array{ cubeSlot, swizzled }).id != kNativeRecordNone);
        CHECK(views() == 2);
        CHECK(hits() == 3);
        UNSCOPED_INFO("another swizzle of the same texture is another view");
        auto other    = swizzled;
        other.swizzle = { 0, 0, 0, 5 };
        REQUIRE(resources->AddTable(std::array{ other }).id != kNativeRecordNone);
        CHECK(views() == 3);
        CHECK(resources->CachedViews() == 3);
        resources->AbandonBatch();

        UNSCOPED_INFO("destroying a texture destroys its views first, as its deleter runs");
        const auto destroyed = resources->TexturesDestroyed();
        plain.texture.reset();
        CHECK(resources->TexturesDestroyed() == destroyed + 1);
        CHECK(resources->CachedViews() == 1);

        UNSCOPED_INFO("a new texture, at a reused address or not, finds no view of the old one");
        auto again = resources->TakeTexture(plainDesc, 0);
        REQUIRE(again.texture);
        swizzled.texture = again.texture.get();
        resources->BeginBatch(0);
        REQUIRE(resources->AddTable(std::array{ swizzled }).id != kNativeRecordNone);
        CHECK(views() == 4);
        CHECK(resources->CachedViews() == 2);
        resources->EndBatch(1);

        UNSCOPED_INFO("a texture recycled through the pool keeps its view, and loses it when the pool destroys it");
        REQUIRE(resources->ReturnTexture(plainDesc, again.texture, 1));
        CHECK(resources->CachedViews() == 2);
        auto recycled = resources->TakeTexture(plainDesc, 1);
        REQUIRE(recycled.texture);
        REQUIRE(recycled.texture.get() == swizzled.texture);
        resources->BeginBatch(1);
        REQUIRE(resources->AddTable(std::array{ swizzled }).id != kNativeRecordNone);
        CHECK(views() == 4);
        CHECK(hits() == 4);
        resources->AbandonBatch();
        REQUIRE(resources->ReturnTexture(plainDesc, recycled.texture, 0));
        resources->ReleaseIdleTextures();
        CHECK(resources->CachedViews() == 1);

        UNSCOPED_INFO("past the limit, only views no batch open or in flight uses are released");
        NativePlumeFrameResourcesOptions bounded     = options;
        bounded.viewCacheLimit                       = 2;
        auto                                 limited = rig.Resources(bounded);
        std::vector<NativePlumeTakenTexture> textures;
        limited->BeginBatch(0);
        for (int index = 0; index < 3; ++index)
        {
            textures.push_back(limited->TakeTexture(plainDesc, 0));
            REQUIRE(textures.back().texture);
            auto slot    = swizzled;
            slot.texture = textures.back().texture.get();
            REQUIRE(limited->AddTable(std::array{ slot }).id != kNativeRecordNone);
        }
        limited->EndBatch(5);
        limited->BeginBatch(4);
        CHECK(limited->CachedViews() == 3);
        limited->AbandonBatch();
        limited->BeginBatch(5);
        CHECK(limited->CachedViews() == 0);
        limited->AbandonBatch();
        textures.clear();

        UNSCOPED_INFO("with the option off every table makes its own views");
        auto off = rig.Resources({ options.shaderFormat });
        auto own = off->TakeTexture(plainDesc, 0);
        REQUIRE(own.texture);
        auto slot    = swizzled;
        slot.texture = own.texture.get();
        off->BeginBatch(0);
        REQUIRE(off->AddTable(std::array{ slot }).id != kNativeRecordNone);
        REQUIRE(off->AddTable(std::array{ slot }).id != kNativeRecordNone);
        CHECK(off->Stats().views == 2);
        CHECK(off->Stats().viewCacheHits == 0);
        CHECK(off->CachedViews() == 0);
        off->AbandonBatch();
        own.texture.reset();
        cube.texture.reset();
    }
}

TEST_CASE("native_plume_frame_resources_view_cache_draw_gpu", "[ctest][native-plume-frame-resources][native_gpu][timeout-180]")
{
    namespace probe  = rerevved::tests::plume_probe;
    const bool d3d12 = probe::D3D12Present(), vulkanPresent = probe::VulkanPresent();
    if (!d3d12 && !vulkanPresent)
        SKIP("neither a D3D12 nor a Vulkan device is present");

    // One guest word in every texel, read as RGBA8 bytes 40 80 C0 FF and as
    // RGB10A2 channels 64, 32, 1020 and 3, which an RGBA8 target stores rounded.
    constexpr std::uint32_t           kWord = 0xFFC08040U;
    const std::array<std::uint8_t, 4> asRgba8{ 0x40, 0x80, 0xC0, 0xFF };
    const std::array<std::uint8_t, 4> asRgb10a2{ 16, 8, 254, 255 };
    const auto                        matches = [](RenderBuffer& readback, const std::array<std::uint8_t, 4>& expected)
    {
        const auto* bytes = static_cast<const std::uint8_t*>(readback.map());
        REQUIRE(bytes);
        std::size_t wrong = 0;
        for (std::size_t texel = 0; texel < std::size_t(kSize) * kSize; ++texel)
            for (std::size_t channel = 0; channel < 4; ++channel)
                if (std::abs(int(bytes[texel * 4 + channel]) - int(expected[channel])) > 1)
                {
                    ++wrong;
                    break;
                }
        readback.unmap();
        return wrong == 0;
    };

    for (const bool vulkan : { false, true })
    {
        INFO(std::format("backend {}", vulkan ? "Vulkan" : "D3D12"));
        if (!(vulkan ? vulkanPresent : d3d12))
        {
            std::cout << std::format("{} is not present on this machine; its half is skipped\n", vulkan ? "Vulkan" : "D3D12");
            continue;
        }
        Rig rig;
        rig.iface = vulkan ? rerevved::tests::vulkan_bench::CreateInterface() : CreateD3D12Interface();
        REQUIRE(rig.iface);
        rig.device = rig.iface->createDevice();
        REQUIRE(rig.device);
        rig.queue = rig.device->createCommandQueue(RenderCommandListType::DIRECT);
        REQUIRE(rig.queue);
        if (!rig.device->getCapabilities().castableFormats)
        {
            std::cout << std::format("{} lacks castable formats; its half is skipped\n", vulkan ? "Vulkan" : "D3D12");
            continue;
        }

        std::vector<std::uint8_t> vertex, pixel;
        if (vulkan)
        {
            const auto bytesOf = [](const std::vector<std::uint32_t>& words)
            {
                const auto* data = reinterpret_cast<const std::uint8_t*>(words.data());
                return std::vector<std::uint8_t>(data, data + words.size() * 4);
            };
            vertex = bytesOf(kVertexSpirv);
            pixel  = bytesOf(kLoadSpirv);
        }
        else
        {
            REQUIRE(CompileShader(kVertexHlsl, "vs_5_1", vertex));
            REQUIRE(CompileShader(kLoadHlsl, "ps_5_1", pixel));
        }
        NativeGraphicsPipelineDesc pipelineDesc;
        pipelineDesc.vertexShader      = vertex;
        pipelineDesc.pixelShader       = pixel;
        pipelineDesc.textureCount      = 1;
        pipelineDesc.renderTargetCount = 1;
        pipelineDesc.targetFormats[0]  = NativeDrawReplayTargetFormat::Rgba8;

        NativePlumeFrameResourcesOptions options;
        options.shaderFormat = vulkan ? RenderShaderFormat::SPIRV : RenderShaderFormat::DXIL;
        options.viewCache    = true;
        auto resources       = rig.Resources(options);

        NativeTextureDesc sourceDesc      = SampledDesc(kSize, NativeTextureFormat::R32Uint);
        sourceDesc.castable               = true;
        const NativeTextureDesc colorDesc = ColorDesc(kSize);
        auto                    source    = resources->TakeTexture(sourceDesc, 0);
        auto                    colorA    = resources->TakeTexture(colorDesc, 0);
        auto                    colorB    = resources->TakeTexture(colorDesc, 0);
        REQUIRE((source.texture && colorA.texture && colorB.texture));
        std::array<std::unique_ptr<RenderBuffer>, 2> readbacks{ rig.device->createBuffer(RenderBufferDesc::ReadbackBuffer(std::uint64_t(kSize) * kSize * 4)), rig.device->createBuffer(RenderBufferDesc::ReadbackBuffer(std::uint64_t(kSize) * kSize * 4)) };
        REQUIRE((readbacks[0] && readbacks[1]));

        NativePlumeTableSlot asColor;
        asColor.texture = source.texture.get();
        asColor.desc    = sourceDesc;
        asColor.format  = NativeTextureFormat::Rgba8;
        auto asPacked   = asColor;
        asPacked.format = NativeTextureFormat::Rgb10a2;

        // A submission left running: its fence and the recorder whose list the GPU may still read.
        struct InFlight
        {
            std::unique_ptr<RenderCommandFence>       fence;
            std::unique_ptr<NativePlumeFrameRecorder> recorder;
        };

        // Draws the texture through the two tables into the two targets and reads both back. With inFlight the
        // submission is not waited for, and the read-back is valid only once inFlight's fence is.
        const auto frame = [&](std::uint64_t completed, const NativePlumeTableSlot& first, const NativePlumeTableSlot& second, bool upload, InFlight* inFlight)
        {
            resources->BeginBatch(completed);
            const auto targetA  = resources->AddTarget({ 1, { colorA.texture.get() }, nullptr });
            const auto targetB  = resources->AddTarget({ 1, { colorB.texture.get() }, nullptr });
            const auto tableA   = resources->AddTable(std::array{ first });
            const auto tableB   = resources->AddTable(std::array{ second });
            const auto sampled  = resources->AddSamplerTable(std::array{ NativeDrawReplaySampler{} });
            const auto pipeline = resources->AddPipeline(pipelineDesc);
            REQUIRE((targetA.id != kNativeRecordNone && targetB.id != kNativeRecordNone && tableA.id != kNativeRecordNone && tableB.id != kNativeRecordNone));
            REQUIRE((sampled.id != kNativeRecordNone && pipeline.id != kNativeRecordNone));

            // Vulkan draws need every root descriptor of the layout; the shaders read none.
            const auto constants = resources->Allocate(256, 256);
            REQUIRE(constants);
            std::optional<NativeUploadRef> range;
            if (upload)
            {
                const std::vector<std::uint32_t> words(std::size_t(kSize) * kSize, kWord);
                range = resources->Allocate(words.size() * 4, 512);
                REQUIRE(range);
                std::memcpy(resources->Data(*range), words.data(), words.size() * 4);
            }
            CHECK(resources->FlushUploads());

            auto                  owned    = std::make_unique<NativePlumeFrameRecorder>(*resources, rig.queue->createCommandList());
            auto&                 recorder = *owned;
            const NativeBufferRef arena{ const_cast<RenderBuffer*>(resources->Upload(0)) };
            recorder.Begin();
            if (upload)
            {
                NativePlumeCopyRecorder copies(recorder.CommandList());
                copies.TransitionTexture({ source.texture.get() }, NativeTextureUse::Common, NativeTextureUse::CopyDestination);
                copies.CopyBufferToTexture({ { source.texture.get() }, arena, { range->offset, kSize, kSize, 1, kSize * 4, NativeTextureFormat::R32Uint }, 0, 0, 0 });
                copies.TransitionTexture({ source.texture.get() }, NativeTextureUse::CopyDestination, NativeTextureUse::ShaderRead);
            }
            for (const auto& [target, table] : { std::pair{ targetA.id, tableA.id }, std::pair{ targetB.id, tableB.id } })
            {
                NativeDrawPlan draw;
                draw.indexed        = false;
                draw.textureCount   = 1;
                draw.tableId        = table;
                draw.samplerTableId = sampled.id;
                draw.plumePipeline  = pipeline.id;
                draw.target         = target;
                draw.viewport       = { 0.0F, 0.0F, float(kSize), float(kSize), 0.0F, 1.0F };
                draw.scissor        = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
                recorder.Transition(draw.target, true, false);
                recorder.BindTarget(draw.target, false);
                recorder.SetViewport(draw.viewport);
                recorder.SetScissor(draw.scissor);
                recorder.SetLayout(draw.textureCount);
                recorder.SetPipeline(draw);
                for (std::uint32_t slot = 0; slot < 3; ++slot)
                    recorder.SetConstants(slot, *constants);
                recorder.SetTables(draw);
                recorder.Draw(draw);
            }
            {
                NativePlumeCopyRecorder copies(recorder.CommandList());
                std::size_t             index = 0;
                for (auto* color : { colorA.texture.get(), colorB.texture.get() })
                {
                    copies.TransitionTexture({ color }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
                    copies.CopyTextureToBuffer({ { color }, { readbacks[index].get() }, { 0, kSize, kSize, 1, kSize * 4, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
                    if (vulkan)
                        REQUIRE(rerevved::tests::vulkan_bench::RecordHostReadBarrier(recorder.CommandList(), *readbacks[index]));
                    ++index;
                }
            }
            recorder.End();
            std::uint64_t fence = 0;
            if (inFlight)
            {
                inFlight->fence = rig.device->createCommandFence();
                REQUIRE(inFlight->fence);
                const RenderCommandList* list = recorder.List();
                REQUIRE(rig.queue->executeCommandListsChecked(&list, 1, nullptr, 0, nullptr, 0, inFlight->fence.get()).status == RenderSubmitStatus::SUBMITTED);
                fence              = ++rig.fences;
                inFlight->recorder = std::move(owned);
            }
            else
                fence = rig.Run(recorder.List());
            resources->EndBatch(fence);
            return fence;
        };
        const auto readable = [&]
        {
            for (auto& readback : readbacks)
                if (vulkan)
                    REQUIRE(rerevved::tests::vulkan_bench::InvalidateMappedBuffer(*readback));
        };

        UNSCOPED_INFO("two formats of one texture are two views, and each samples as its format");
        const auto first = frame(0, asColor, asPacked, true, nullptr);
        readable();
        CHECK(resources->Stats().views == 2);
        CHECK(resources->CachedViews() == 2);
        CHECK(matches(*readbacks[0], asRgba8));
        CHECK(matches(*readbacks[1], asRgb10a2));

        // Big copies queued ahead of the second batch, so that it is still pending when the texture is returned and
        // the older batches are reclaimed. The list is kept until the batch behind it completes.
        auto busySource = rig.device->createTexture(RenderTextureDesc::Texture2D(4096, 4096, 1, RenderFormat::R8G8B8A8_UNORM));
        auto busyTarget = rig.device->createTexture(RenderTextureDesc::Texture2D(4096, 4096, 1, RenderFormat::R8G8B8A8_UNORM));
        REQUIRE((busySource && busyTarget));
        const auto queueBusyWork = [&]
        {
            auto list = rig.queue->createCommandList();
            REQUIRE(list);
            list->begin();
            const std::array barriers{ RenderTextureBarrier(busySource.get(), RenderTextureLayout::COPY_SOURCE), RenderTextureBarrier(busyTarget.get(), RenderTextureLayout::COPY_DEST) };
            list->barriers(RenderBarrierStage::COPY, nullptr, 0, barriers.data(), std::uint32_t(barriers.size()));
            for (int copy = 0; copy < 48; ++copy)
                list->copyTexture(busyTarget.get(), busySource.get());
            list->end();
            const RenderCommandList* raw = list.get();
            REQUIRE(rig.queue->executeCommandListsChecked(&raw, 1).status == RenderSubmitStatus::SUBMITTED);
            return list;
        };

        // The second batch draws through the kept views while the texture is returned under its fence and the older
        // batches are reclaimed: the texture and its views must outlive that fence. An attempt whose batch completed
        // before the check proves nothing, so it is repeated with a new texture; one attempt must overlap.
        UNSCOPED_INFO("a texture released under the fence of a pending batch that uses its kept views keeps them until that fence completes");
        constexpr int kAttempts  = 8;
        int           overlapped = 0, attempts = 0;
        std::uint64_t completed = first, second = first;
        for (; attempts < kAttempts && !overlapped; ++attempts)
        {
            if (attempts)
            {
                source = resources->TakeTexture(sourceDesc, completed);
                REQUIRE(source.texture);
                asColor.texture = asPacked.texture = source.texture.get();
                completed                          = frame(completed, asColor, asPacked, true, nullptr);
            }
            const auto views = resources->Stats().views, hits = resources->Stats().viewCacheHits;
            const auto busy = queueBusyWork();
            InFlight   running;
            second = frame(completed, asPacked, asColor, false, &running);
            CHECK(resources->Stats().views == views);
            CHECK(resources->Stats().viewCacheHits == hits + 2);
            const auto destroyed = resources->TexturesDestroyed();
            REQUIRE(resources->ReturnTexture(sourceDesc, source.texture, second));
            resources->Reclaim(completed);
            resources->ReleaseIdleTextures();
            CHECK(resources->TexturesDestroyed() == destroyed);
            CHECK(resources->CachedViews() == 2);
            // Polled after the checks: a batch pending now was pending while they ran.
            const bool pending = rig.queue->waitForCommandFence(running.fence.get(), 0).status != RenderWaitStatus::SIGNALED;
            overlapped += pending;
            REQUIRE(rig.queue->waitForCommandFence(running.fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);
            readable();
            UNSCOPED_INFO("the pending batch read the kept views, each still its own format");
            CHECK(matches(*readbacks[0], asRgb10a2));
            CHECK(matches(*readbacks[1], asRgba8));
            resources->Reclaim(second);
            resources->ReleaseIdleTextures();
            CHECK(resources->TexturesDestroyed() == destroyed + 1);
            CHECK(resources->CachedViews() == 0);
            completed = second;
        }
        std::cout << std::format("{}: the second batch was pending at the check on attempt {} of {}\n", vulkan ? "Vulkan" : "D3D12", overlapped ? attempts : 0, kAttempts);
        REQUIRE(overlapped == 1);
        REQUIRE(resources->ReturnTexture(colorDesc, colorA.texture, second));
        REQUIRE(resources->ReturnTexture(colorDesc, colorB.texture, second));
    }
}
