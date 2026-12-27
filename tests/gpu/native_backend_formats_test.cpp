// CPU-only pins of the enum-to-API tables. Expected values are written out
// literally, not read back from the table, so a changed row fails here.

#include "gpu/d3d12/native_backend_formats.h"
#include "gpu/d3d12/native_d3d12_copy_recorder.h"
#include "gpu/d3d12/native_d3d12_texture.h"
#include "native_bench_format_fallbacks.h"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>

namespace
{

using namespace rerevved::gpu;
using plume::RenderBlend;
using plume::RenderBlendOperation;
using plume::RenderFormat;

struct TextureCase
{
    NativeDrawReplayTextureFormat format;
    DXGI_FORMAT                   d3d12;
    RenderFormat                  plume;
};

struct TargetCase
{
    NativeDrawReplayTargetFormat format;
    DXGI_FORMAT                  d3d12;
    RenderFormat                 plume;
};

struct FactorCase
{
    NativeDrawReplayBlendFactor factor;
    D3D12_BLEND                 d3d12;
    RenderBlend                 plume;
    int                         plumeValue;
};

struct OpCase
{
    NativeDrawReplayBlendOp op;
    D3D12_BLEND_OP          d3d12;
    RenderBlendOperation    plume;
    int                     plumeValue;
};

constexpr std::array kTextures{
    TextureCase{ NativeDrawReplayTextureFormat::Rgba8, DXGI_FORMAT_R8G8B8A8_UNORM, RenderFormat::R8G8B8A8_UNORM },
    TextureCase{ NativeDrawReplayTextureFormat::R8, DXGI_FORMAT_R8_UNORM, RenderFormat::R8_UNORM },
    TextureCase{ NativeDrawReplayTextureFormat::Bc1, DXGI_FORMAT_BC1_UNORM, RenderFormat::BC1_UNORM },
    TextureCase{ NativeDrawReplayTextureFormat::Bc2, DXGI_FORMAT_BC2_UNORM, RenderFormat::BC2_UNORM },
    TextureCase{ NativeDrawReplayTextureFormat::Bc3, DXGI_FORMAT_BC3_UNORM, RenderFormat::BC3_UNORM },
    TextureCase{ NativeDrawReplayTextureFormat::Rgba16Float, DXGI_FORMAT_R16G16B16A16_FLOAT, RenderFormat::R16G16B16A16_FLOAT },
    TextureCase{ NativeDrawReplayTextureFormat::Rg16Float, DXGI_FORMAT_R16G16_FLOAT, RenderFormat::R16G16_FLOAT },
    TextureCase{ NativeDrawReplayTextureFormat::R32Float, DXGI_FORMAT_R32_FLOAT, RenderFormat::R32_FLOAT },
    TextureCase{ NativeDrawReplayTextureFormat::Rgb10a2, DXGI_FORMAT_R10G10B10A2_UNORM, RenderFormat::R10G10B10A2_UNORM },
    TextureCase{ NativeDrawReplayTextureFormat::R32Uint, DXGI_FORMAT_R32_UINT, RenderFormat::R32_UINT },
};

constexpr std::array kTargets{
    TargetCase{ NativeDrawReplayTargetFormat::Rgba8, DXGI_FORMAT_R8G8B8A8_UNORM, RenderFormat::R8G8B8A8_UNORM },
    TargetCase{ NativeDrawReplayTargetFormat::Rgb10a2, DXGI_FORMAT_R10G10B10A2_UNORM, RenderFormat::R10G10B10A2_UNORM },
    TargetCase{ NativeDrawReplayTargetFormat::Rg16Snorm, DXGI_FORMAT_R16G16_SNORM, RenderFormat::R16G16_SNORM },
};

constexpr std::array kFactors{
    FactorCase{ NativeDrawReplayBlendFactor::Zero, D3D12_BLEND_ZERO, RenderBlend::ZERO, 1 },
    FactorCase{ NativeDrawReplayBlendFactor::One, D3D12_BLEND_ONE, RenderBlend::ONE, 2 },
    FactorCase{ NativeDrawReplayBlendFactor::SourceColor, D3D12_BLEND_SRC_COLOR, RenderBlend::SRC_COLOR, 3 },
    FactorCase{ NativeDrawReplayBlendFactor::InverseSourceColor, D3D12_BLEND_INV_SRC_COLOR, RenderBlend::INV_SRC_COLOR, 4 },
    FactorCase{ NativeDrawReplayBlendFactor::SourceAlpha, D3D12_BLEND_SRC_ALPHA, RenderBlend::SRC_ALPHA, 5 },
    FactorCase{ NativeDrawReplayBlendFactor::InverseSourceAlpha, D3D12_BLEND_INV_SRC_ALPHA, RenderBlend::INV_SRC_ALPHA, 6 },
    FactorCase{ NativeDrawReplayBlendFactor::DestinationAlpha, D3D12_BLEND_DEST_ALPHA, RenderBlend::DEST_ALPHA, 7 },
    FactorCase{ NativeDrawReplayBlendFactor::InverseDestinationAlpha, D3D12_BLEND_INV_DEST_ALPHA, RenderBlend::INV_DEST_ALPHA, 8 },
    FactorCase{ NativeDrawReplayBlendFactor::DestinationColor, D3D12_BLEND_DEST_COLOR, RenderBlend::DEST_COLOR, 9 },
    FactorCase{ NativeDrawReplayBlendFactor::InverseDestinationColor, D3D12_BLEND_INV_DEST_COLOR, RenderBlend::INV_DEST_COLOR, 10 },
    FactorCase{ NativeDrawReplayBlendFactor::SourceAlphaSaturated, D3D12_BLEND_SRC_ALPHA_SAT, RenderBlend::SRC_ALPHA_SAT, 11 },
    FactorCase{ NativeDrawReplayBlendFactor::BlendFactor, D3D12_BLEND_BLEND_FACTOR, RenderBlend::BLEND_FACTOR, 12 },
    FactorCase{ NativeDrawReplayBlendFactor::InverseBlendFactor, D3D12_BLEND_INV_BLEND_FACTOR, RenderBlend::INV_BLEND_FACTOR, 13 },
};

constexpr std::array kOps{
    OpCase{ NativeDrawReplayBlendOp::Add, D3D12_BLEND_OP_ADD, RenderBlendOperation::ADD, 1 },
    OpCase{ NativeDrawReplayBlendOp::Subtract, D3D12_BLEND_OP_SUBTRACT, RenderBlendOperation::SUBTRACT, 2 },
    OpCase{ NativeDrawReplayBlendOp::ReverseSubtract, D3D12_BLEND_OP_REV_SUBTRACT, RenderBlendOperation::REV_SUBTRACT, 3 },
    OpCase{ NativeDrawReplayBlendOp::Minimum, D3D12_BLEND_OP_MIN, RenderBlendOperation::MIN, 4 },
    OpCase{ NativeDrawReplayBlendOp::Maximum, D3D12_BLEND_OP_MAX, RenderBlendOperation::MAX, 5 },
};

} // namespace

TEST_CASE("native_backend_formats_texture", "[ctest][native-backend-formats]")
{
    // The list ends at the current last enumerator; a value appended later is not covered.
    REQUIRE(kTextures.size() == static_cast<std::size_t>(NativeDrawReplayTextureFormat::R32Uint) + 1);
    for (std::size_t index = 0; index < kTextures.size(); ++index)
    {
        const auto& row = kTextures[index];
        INFO("index " << index);
        REQUIRE(static_cast<std::size_t>(row.format) == index);
        CHECK(NativeTextureFormatD3D12(row.format) == row.d3d12);
        CHECK(NativeTextureFormatPlume(row.format) == row.plume);
    }
    const auto outOfRange = static_cast<NativeDrawReplayTextureFormat>(200);
    CHECK(NativeTextureFormatD3D12(outOfRange) == DXGI_FORMAT_UNKNOWN);
    CHECK(NativeTextureFormatPlume(outOfRange) == RenderFormat::UNKNOWN);
}

TEST_CASE("native_backend_formats_target", "[ctest][native-backend-formats]")
{
    REQUIRE(kTargets.size() == static_cast<std::size_t>(NativeDrawReplayTargetFormat::Rg16Snorm) + 1);
    for (std::size_t index = 0; index < kTargets.size(); ++index)
    {
        const auto& row = kTargets[index];
        INFO("index " << index);
        REQUIRE(static_cast<std::size_t>(row.format) == index);
        CHECK(NativeTargetFormatD3D12(row.format) == row.d3d12);
        CHECK(NativeTargetFormatPlume(row.format) == row.plume);
    }
    const auto outOfRange = static_cast<NativeDrawReplayTargetFormat>(200);
    CHECK(NativeTargetFormatD3D12(outOfRange) == DXGI_FORMAT_UNKNOWN);
    CHECK(NativeTargetFormatPlume(outOfRange) == RenderFormat::UNKNOWN);
}

TEST_CASE("native_backend_formats_depth", "[ctest][native-backend-formats]")
{
    CHECK(NativeDepthFormatD3D12(NativeDepthFormat::D24S8) == DXGI_FORMAT_D24_UNORM_S8_UINT);
    CHECK(NativeDepthFormatPlume(NativeDepthFormat::D24S8) == RenderFormat::D24_UNORM_S8_UINT);
    const auto outOfRange = static_cast<NativeDepthFormat>(200);
    CHECK(NativeDepthFormatD3D12(outOfRange) == DXGI_FORMAT_UNKNOWN);
    CHECK(NativeDepthFormatPlume(outOfRange) == RenderFormat::UNKNOWN);
}

TEST_CASE("native_backend_formats_blend", "[ctest][native-backend-formats]")
{
    REQUIRE(kFactors.size() == static_cast<std::size_t>(NativeDrawReplayBlendFactor::InverseBlendFactor) + 1);
    for (std::size_t index = 0; index < kFactors.size(); ++index)
    {
        const auto& row = kFactors[index];
        INFO("index " << index);
        REQUIRE(static_cast<std::size_t>(row.factor) == index);
        CHECK(NativeBlendFactorD3D12(row.factor) == row.d3d12);
        CHECK(NativeBlendFactorPlume(row.factor) == row.plume);
        CHECK(static_cast<int>(NativeBlendFactorPlume(row.factor)) == row.plumeValue);
    }
    REQUIRE(kOps.size() == static_cast<std::size_t>(NativeDrawReplayBlendOp::Maximum) + 1);
    for (std::size_t index = 0; index < kOps.size(); ++index)
    {
        const auto& row = kOps[index];
        INFO("index " << index);
        REQUIRE(static_cast<std::size_t>(row.op) == index);
        CHECK(NativeBlendOpD3D12(row.op) == row.d3d12);
        CHECK(NativeBlendOpPlume(row.op) == row.plume);
        CHECK(static_cast<int>(NativeBlendOpPlume(row.op)) == row.plumeValue);
    }
    const auto badFactor = static_cast<NativeDrawReplayBlendFactor>(200);
    const auto badOp     = static_cast<NativeDrawReplayBlendOp>(200);
    CHECK(NativeBlendFactorD3D12(badFactor) == D3D12_BLEND_ONE);
    CHECK(NativeBlendFactorPlume(badFactor) == RenderBlend::ONE);
    CHECK(NativeBlendOpD3D12(badOp) == D3D12_BLEND_OP_ADD);
    CHECK(NativeBlendOpPlume(badOp) == RenderBlendOperation::ADD);
}

TEST_CASE("native_backend_formats_bench_fallbacks", "[ctest][native-backend-formats]")
{
    using namespace rerevved::tests;
    // Out-of-range values keep the bench's own results: formats become
    // RGBA8 in both columns, blend values follow the enum order plus one.
    const auto badTexture = static_cast<NativeDrawReplayTextureFormat>(200);
    CHECK(benchTextureFormat(badTexture).first == RenderFormat::R8G8B8A8_UNORM);
    CHECK(benchTextureFormat(badTexture).second == DXGI_FORMAT_R8G8B8A8_UNORM);
    const auto badTarget = static_cast<NativeDrawReplayTargetFormat>(200);
    CHECK(benchTargetFormat(badTarget).first == RenderFormat::R8G8B8A8_UNORM);
    CHECK(benchTargetFormat(badTarget).second == DXGI_FORMAT_R8G8B8A8_UNORM);
    const auto badFactor = static_cast<NativeDrawReplayBlendFactor>(200);
    // No D3D12 value is asserted for out-of-range blend inputs: HEAD cast them to an out-of-range enum.
    CHECK(static_cast<int>(benchBlendPlume(badFactor)) == 201);
    const auto badOp = static_cast<NativeDrawReplayBlendOp>(200);
    CHECK(static_cast<int>(benchBlendOpPlume(badOp)) == 201);
    // In range the bench and the table agree.
    for (const auto& row : kTextures)
    {
        CHECK(benchTextureFormat(row.format).first == row.plume);
        CHECK(benchTextureFormat(row.format).second == row.d3d12);
    }
    for (const auto& row : kTargets)
    {
        CHECK(benchTargetFormat(row.format).first == row.plume);
        CHECK(benchTargetFormat(row.format).second == row.d3d12);
    }
    for (const auto& row : kFactors)
    {
        CHECK(benchBlendPlume(row.factor) == row.plume);
        CHECK(benchBlendD3D12(row.factor) == row.d3d12);
    }
    for (const auto& row : kOps)
    {
        CHECK(benchBlendOpPlume(row.op) == row.plume);
        CHECK(benchBlendOpD3D12(row.op) == row.d3d12);
    }
}

TEST_CASE("native_backend_formats_resource", "[ctest][native-backend-formats]")
{
    struct Row
    {
        NativeTextureFormat format;
        DXGI_FORMAT         d3d12;
        RenderFormat        plume;
    };

    constexpr std::array rows{
        Row{ NativeTextureFormat::Unknown, DXGI_FORMAT_UNKNOWN, RenderFormat::UNKNOWN },
        Row{ NativeTextureFormat::Rgba8, DXGI_FORMAT_R8G8B8A8_UNORM, RenderFormat::R8G8B8A8_UNORM },
        Row{ NativeTextureFormat::R8, DXGI_FORMAT_R8_UNORM, RenderFormat::R8_UNORM },
        Row{ NativeTextureFormat::Bc1, DXGI_FORMAT_BC1_UNORM, RenderFormat::BC1_UNORM },
        Row{ NativeTextureFormat::Bc2, DXGI_FORMAT_BC2_UNORM, RenderFormat::BC2_UNORM },
        Row{ NativeTextureFormat::Bc3, DXGI_FORMAT_BC3_UNORM, RenderFormat::BC3_UNORM },
        Row{ NativeTextureFormat::Rgba16Float, DXGI_FORMAT_R16G16B16A16_FLOAT, RenderFormat::R16G16B16A16_FLOAT },
        Row{ NativeTextureFormat::Rg16Float, DXGI_FORMAT_R16G16_FLOAT, RenderFormat::R16G16_FLOAT },
        Row{ NativeTextureFormat::R32Float, DXGI_FORMAT_R32_FLOAT, RenderFormat::R32_FLOAT },
        Row{ NativeTextureFormat::Rgb10a2, DXGI_FORMAT_R10G10B10A2_UNORM, RenderFormat::R10G10B10A2_UNORM },
        Row{ NativeTextureFormat::R32Uint, DXGI_FORMAT_R32_UINT, RenderFormat::R32_UINT },
        Row{ NativeTextureFormat::Rg16Snorm, DXGI_FORMAT_R16G16_SNORM, RenderFormat::R16G16_SNORM },
        Row{ NativeTextureFormat::Depth24Stencil8, DXGI_FORMAT_R24G8_TYPELESS, RenderFormat::D24_UNORM_S8_UINT },
    };
    REQUIRE(rows.size() == static_cast<std::size_t>(NativeTextureFormat::Depth24Stencil8) + 1);
    for (std::size_t index = 0; index < rows.size(); ++index)
    {
        INFO("index " << index);
        REQUIRE(static_cast<std::size_t>(rows[index].format) == index);
        CHECK(NativeResourceFormatD3D12(rows[index].format) == rows[index].d3d12);
        CHECK(NativeResourceFormatPlume(rows[index].format) == rows[index].plume);
        if (index)
            CHECK(NativeResourceFormatFromD3D12(rows[index].d3d12) == rows[index].format);
    }
    CHECK(NativeResourceFormatD3D12(static_cast<NativeTextureFormat>(200)) == DXGI_FORMAT_UNKNOWN);
    CHECK(NativeResourceFormatFromD3D12(DXGI_FORMAT_D32_FLOAT) == NativeTextureFormat::Unknown);
    // The replay enums reach the same D3D12 formats through the resource table.
    for (const auto& row : kTextures)
        CHECK(NativeResourceFormatD3D12(NativeTextureFormatOf(row.format)) == row.d3d12);
    for (const auto& row : kTargets)
        CHECK(NativeResourceFormatD3D12(NativeTextureFormatOf(row.format)) == row.d3d12);
    CHECK(NativeTextureFormatOf(static_cast<NativeDrawReplayTextureFormat>(200)) == NativeTextureFormat::Unknown);
    CHECK(NativeTextureFormatOf(static_cast<NativeDrawReplayTargetFormat>(200)) == NativeTextureFormat::Unknown);
}

TEST_CASE("native_backend_formats_texture_request", "[ctest][native-backend-formats]")
{
    // A request becomes the D3D12 values the executor always created, and
    // keys, as the same allocation, exactly what its created resource keys as.
    NativeTextureDesc color;
    color.width        = 1280;
    color.height       = 720;
    color.sampleCount  = 4;
    color.format       = NativeTextureFormat::Rgb10a2;
    color.usage        = kNativeTextureColorTarget;
    color.initialUse   = NativeTextureInitialUse::ColorTarget;
    const auto request = MakeD3D12TextureRequest(color);
    CHECK(request.heap.Type == D3D12_HEAP_TYPE_DEFAULT);
    CHECK(request.heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_UNKNOWN);
    CHECK(request.heap.MemoryPoolPreference == D3D12_MEMORY_POOL_UNKNOWN);
    CHECK(request.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D);
    CHECK(request.desc.Alignment == 0);
    CHECK(request.desc.Width == 1280);
    CHECK(request.desc.Height == 720);
    CHECK(request.desc.DepthOrArraySize == 1);
    CHECK(request.desc.MipLevels == 1);
    CHECK(request.desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
    CHECK(request.desc.SampleDesc.Count == 4);
    CHECK(request.desc.SampleDesc.Quality == 0);
    CHECK(request.desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN);
    CHECK(request.desc.Flags == D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    CHECK(request.state == D3D12_RESOURCE_STATE_RENDER_TARGET);
    CHECK(!request.hasClearValue);
    CHECK(pooledTextureKey(color) == pooledTextureKey(request.desc));

    NativeTextureDesc depth = color;
    depth.format            = NativeTextureFormat::Depth24Stencil8;
    depth.usage             = kNativeTextureDepthTarget;
    depth.initialUse        = NativeTextureInitialUse::DepthTarget;
    const auto depthRequest = MakeD3D12TextureRequest(depth);
    CHECK(depthRequest.desc.Format == DXGI_FORMAT_R24G8_TYPELESS);
    CHECK(depthRequest.desc.Flags == D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    CHECK(depthRequest.state == D3D12_RESOURCE_STATE_DEPTH_WRITE);
    CHECK(pooledTextureKey(depth) == pooledTextureKey(depthRequest.desc));
    CHECK(pooledTextureKey(depth) != pooledTextureKey(color));

    NativeTextureDesc cube;
    cube.width             = 64;
    cube.height            = 64;
    cube.arraySize         = 6;
    cube.mipLevels         = 7;
    cube.format            = NativeTextureFormat::Bc1;
    cube.usage             = kNativeTextureSampled | kNativeTextureCopyDest;
    const auto cubeRequest = MakeD3D12TextureRequest(cube);
    CHECK(cubeRequest.desc.DepthOrArraySize == 6);
    CHECK(cubeRequest.desc.MipLevels == 7);
    CHECK(cubeRequest.desc.Flags == D3D12_RESOURCE_FLAG_NONE);
    CHECK(cubeRequest.state == D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(pooledTextureKey(cube) == pooledTextureKey(cubeRequest.desc));
    // Use bits that name no D3D12 flag do not split an allocation.
    NativeTextureDesc plain = cube;
    plain.usage             = 0;
    CHECK(pooledTextureKey(plain) == pooledTextureKey(cube));

    // Castability separates allocations, as it did, and a clear value is
    // carried in the texture's own format without splitting them.
    NativeTextureDesc words = color;
    words.sampleCount       = 1;
    words.format            = NativeTextureFormat::R32Uint;
    words.castable          = true;
    CHECK(pooledTextureKey(words).castable);
    CHECK(pooledTextureKey(words) == pooledTextureKey(MakeD3D12TextureRequest(words).desc, true));
    NativeTextureDesc single  = color;
    single.sampleCount        = 1;
    NativeTextureDesc cleared = single;
    cleared.hasClearColor     = true;
    cleared.clearColor        = { 0.25F, 0.5F, 0.75F, 1.0F };
    const auto clearRequest   = MakeD3D12TextureRequest(cleared);
    REQUIRE(clearRequest.hasClearValue);
    CHECK(clearRequest.clearValue.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
    CHECK(clearRequest.clearValue.Color[2] == 0.75F);
    CHECK(pooledTextureKey(cleared) == pooledTextureKey(single));

    // An existing resource's description returns the request it came from,
    // alignment included, and refuses what a request cannot name.
    auto reported        = request.desc;
    reported.Alignment   = D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT;
    const auto described = NativeTextureDescOf(reported);
    REQUIRE(described);
    CHECK(described->alignment == D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT);
    CHECK(described->format == NativeTextureFormat::Rgb10a2);
    CHECK(described->usage == kNativeTextureColorTarget);
    CHECK(MakeD3D12TextureRequest(*described).desc.Alignment == D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT);
    auto simultaneous = request.desc;
    simultaneous.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    CHECK(!NativeTextureDescOf(simultaneous));
    auto buffer      = request.desc;
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    CHECK(!NativeTextureDescOf(buffer));
    auto odd   = request.desc;
    odd.Format = DXGI_FORMAT_D32_FLOAT;
    CHECK(!NativeTextureDescOf(odd));
}

TEST_CASE("native_backend_formats_texture_report", "[ctest][native-backend-formats]")
{
    // The hook reports the clear member the format selects, never both.
    static rerevved::gpu::detail::NativeTextureCreation seen;
    static int                                          calls;
    calls = 0;
    seen  = {};
    static const rerevved::gpu::detail::NativeCommandListHook hook{ nullptr, nullptr, nullptr, nullptr, nullptr, [](void*, const rerevved::gpu::detail::NativeTextureCreation& created)
                                                                    {
                                                                        seen = created;
                                                                        ++calls;
                                                                    },
                                                                    nullptr };
    NativeTextureDesc color;
    color.width         = 8;
    color.height        = 8;
    color.format        = NativeTextureFormat::Rgba8;
    color.usage         = kNativeTextureColorTarget;
    color.initialUse    = NativeTextureInitialUse::ColorTarget;
    color.hasClearColor = true;
    color.clearColor    = { 0.25F, 0.5F, 0.75F, 1.0F };
    ReportD3D12TextureCreated(&hook, MakeD3D12TextureRequest(color));
    REQUIRE(calls == 1);
    CHECK(seen.hasClearValue);
    CHECK(seen.clearFormat == DXGI_FORMAT_R8G8B8A8_UNORM);
    CHECK(seen.clearColor[1] == 0.5F);
    CHECK(seen.clearDepth == 0.0F);
    CHECK(seen.clearStencil == 0);
    CHECK(seen.initialLayout == 0xFFFFFFFFU);

    auto depth                    = MakeD3D12TextureRequest(color);
    depth.clearValue.Format       = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depth.clearValue.DepthStencil = { 1.0F, 7 };
    ReportD3D12TextureCreated(&hook, depth);
    REQUIRE(calls == 2);
    CHECK(seen.clearDepth == 1.0F);
    CHECK(seen.clearStencil == 7);
    CHECK(seen.clearColor[0] == 0.0F);

    color.hasClearColor = false;
    ReportD3D12TextureCreated(nullptr, MakeD3D12TextureRequest(color));
    CHECK(calls == 2);
}

TEST_CASE("native_backend_formats_use_states", "[ctest][native-backend-formats]")
{
    // The states each use records, written out so a changed mapping fails here.
    constexpr D3D12_RESOURCE_STATES kShaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    CHECK(D3D12TextureStates(NativeTextureUse::Common) == D3D12_RESOURCE_STATE_COMMON);
    CHECK(D3D12TextureStates(NativeTextureUse::ColorTarget) == D3D12_RESOURCE_STATE_RENDER_TARGET);
    CHECK(D3D12TextureStates(NativeTextureUse::DepthWrite) == D3D12_RESOURCE_STATE_DEPTH_WRITE);
    CHECK(D3D12TextureStates(NativeTextureUse::ShaderRead) == kShaderRead);
    CHECK(D3D12TextureStates(NativeTextureUse::ShaderRead) == 0xC0);
    CHECK(D3D12TextureStates(NativeTextureUse::PixelShaderRead) == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    CHECK(D3D12TextureStates(NativeTextureUse::CopySource) == D3D12_RESOURCE_STATE_COPY_SOURCE);
    CHECK(D3D12TextureStates(NativeTextureUse::CopyDestination) == D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(D3D12TextureStates(NativeTextureUse::Present) == D3D12_RESOURCE_STATE_PRESENT);
    CHECK(D3D12BufferStates(NativeBufferUse::VertexConstant) == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    CHECK(D3D12BufferStates(NativeBufferUse::Index) == D3D12_RESOURCE_STATE_INDEX_BUFFER);
    CHECK(D3D12BufferStates(NativeBufferUse::CopySource) == D3D12_RESOURCE_STATE_COPY_SOURCE);
    CHECK(D3D12BufferStates(NativeBufferUse::CopyDestination) == D3D12_RESOURCE_STATE_COPY_DEST);
}

TEST_CASE("native_backend_formats_copy_layout", "[ctest][native-backend-formats]")
{
    // A footprint of every table format survives the neutral layout with each field.
    for (std::size_t index = 1; index < kNativeResourceFormats.size(); ++index)
    {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        footprint.Offset    = 512 * index;
        footprint.Footprint = { kNativeResourceFormats[index].d3d12, 64 + UINT(index), 32 + UINT(index), 1, 256 };
        const auto layout   = NativeCopyLayoutOf(footprint, NativeResourceFormatFromD3D12(footprint.Footprint.Format));
        INFO("index " << index);
        CHECK(layout.format == static_cast<NativeTextureFormat>(index));
        const auto back = D3D12Footprint(layout);
        CHECK(back.Offset == footprint.Offset);
        CHECK(back.Footprint.Format == footprint.Footprint.Format);
        CHECK(back.Footprint.Width == footprint.Footprint.Width);
        CHECK(back.Footprint.Height == footprint.Footprint.Height);
        CHECK(back.Footprint.Depth == footprint.Footprint.Depth);
        CHECK(back.Footprint.RowPitch == footprint.Footprint.RowPitch);
    }
    // Every replay texture and target format maps to the DXGI format its description uses.
    for (const auto& row : kTextures)
        CHECK(NativeResourceFormatD3D12(NativeTextureFormatOf(row.format)) == row.d3d12);
    for (const auto& row : kTargets)
        CHECK(NativeResourceFormatD3D12(NativeTextureFormatOf(row.format)) == row.d3d12);
}
