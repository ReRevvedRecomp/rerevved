// No-GPU checks of the Vulkan route's selection and gating: the shader format
// each API takes, the artifact a pack variant holds in each format, the gate
// that lists what the build lacks for native_api=vulkan, the presenter's output
// judgement and the helper factory's SPIR-V refusal.

#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/native_executor.h"
#include "gpu/native_shader_format.h"
#include "gpu/native_shader_pack_pins.h"
#include "gpu/native_vulkan_parts.h"
#include "gpu/present/native_present_output.h"

#if defined(_WIN32)
#include "gpu/plume/native_plume_helpers.h"

#include <plume_render_interface.h>
#endif

#include <catch2/catch_test_macros.hpp>

// The build's SPIR-V present arrays, present only when it compiled them.
#if defined(REREVVED_NATIVE_PRESENT_SPIRV)
#include "native_immediate_pixel_spirv.h"
#include "native_immediate_vertex_spirv.h"
#include "native_present_pixel_spirv.h"
#include "native_present_vertex_spirv.h"
#endif

#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace rerevved::gpu;

namespace
{

constexpr NativePresentOutputShape kGoodShape{ true, true, 1280, 720, 1, 1, 1 };

#if defined(REREVVED_NATIVE_HELPER_SPIRV) || defined(REREVVED_NATIVE_PRESENT_SPIRV)
// One SPIR-V byte array of the build: a whole number of words that opens with the
// SPIR-V magic number and names its entry point.
struct SpirvBytes
{
    const unsigned char* data;
    std::size_t          size;
    const char*          entry;
};

template <std::size_t N>
constexpr SpirvBytes Bytes(const unsigned char (&array)[N], const char* entry)
{
    return { array, N, entry };
}

enum class Resource
{
    SampledImage,
    Sampler,
    UniformBuffer,
    Other
};

using Binding = std::pair<std::uint32_t, std::uint32_t>;

// What a module declares, read from its words: the execution model of its entry point, the
// (set, binding) of every decorated resource with the kind of descriptor it needs, and whether
// any image is multisampled.
struct SpirvFacts
{
    bool                        valid = false;
    std::uint32_t               model = ~0U;
    std::map<Binding, Resource> bindings;
    bool                        multisample  = false;
    bool                        hasEntry     = false;
    bool                        pushConstant = false;
};

SpirvFacts DecodeSpirv(const SpirvBytes& shader)
{
    SpirvFacts facts;
    if (shader.size < 20 || shader.size % 4 != 0)
        return facts;
    std::vector<std::uint32_t> words(shader.size / 4);
    std::memcpy(words.data(), shader.data, shader.size);
    // Magic, a version of 1.0 or later and a nonzero id bound.
    if (words[0] != 0x07230203U || words[1] < 0x00010000U || words[3] == 0)
        return facts;
    std::map<std::uint32_t, std::uint32_t> sets;
    std::map<std::uint32_t, std::uint32_t> bindings;
    std::map<std::uint32_t, Resource>      typeKinds;      // id of an image, sampler or struct type
    std::map<std::uint32_t, std::uint32_t> pointerTargets; // pointer type id -> pointee id
    std::map<std::uint32_t, std::uint32_t> pointerClasses; // pointer type id -> storage class
    std::map<std::uint32_t, std::uint32_t> variableTypes;  // variable id -> pointer type id
    for (std::size_t at = 5; at < words.size();)
    {
        const std::uint32_t op    = words[at] & 0xFFFFU;
        const std::size_t   count = words[at] >> 16;
        if (count == 0 || at + count > words.size())
            return facts;
        if (op == 15 && count >= 4)
        {
            // OpEntryPoint: execution model, entry id, then the name.
            facts.model      = words[at + 1];
            const char* name = reinterpret_cast<const char*>(&words[at + 3]);
            facts.hasEntry   = std::string_view(name, strnlen(name, (count - 3) * 4)) == shader.entry;
        }
        else if (op == 71 && count >= 4)
        {
            // OpDecorate: DescriptorSet is 34 and Binding 33.
            if (words[at + 2] == 34)
                sets[words[at + 1]] = words[at + 3];
            else if (words[at + 2] == 33)
                bindings[words[at + 1]] = words[at + 3];
        }
        else if (op == 25 && count >= 8)
        {
            // OpTypeImage: result, sampled type, dim, depth, arrayed, MS, sampled (1 sampled, 2 storage), format.
            facts.multisample        = facts.multisample || words[at + 6] == 1;
            typeKinds[words[at + 1]] = words[at + 7] == 1 ? Resource::SampledImage : Resource::Other;
        }
        else if (op == 26 && count >= 2)
        {
            typeKinds[words[at + 1]] = Resource::Sampler;
        }
        else if (op == 30 && count >= 2)
        {
            typeKinds[words[at + 1]] = Resource::UniformBuffer;
        }
        else if (op == 32 && count >= 4)
        {
            // OpTypePointer: result, storage class, pointee.
            pointerClasses[words[at + 1]] = words[at + 2];
            pointerTargets[words[at + 1]] = words[at + 3];
        }
        else if (op == 59 && count >= 4)
        {
            // OpVariable: result type, result id, storage class.
            variableTypes[words[at + 2]] = words[at + 1];
            // Storage class 9 is PushConstant.
            facts.pushConstant = facts.pushConstant || words[at + 3] == 9;
        }
        at += count;
    }
    for (const auto& [id, binding] : bindings)
    {
        const auto set = sets.find(id);
        const auto var = variableTypes.find(id);
        if (set == sets.end() || var == variableTypes.end())
            continue;
        Resource            kind    = Resource::Other;
        const std::uint32_t pointer = var->second;
        const auto          target  = typeKinds.find(pointerTargets[pointer]);
        if (target != typeKinds.end())
        {
            // A struct is a uniform buffer only in the Uniform storage class (2); images and
            // samplers sit in UniformConstant (0).
            const std::uint32_t storage = pointerClasses[pointer];
            if (target->second == Resource::UniformBuffer)
                kind = storage == 2 ? Resource::UniformBuffer : Resource::Other;
            else
                kind = storage == 0 ? target->second : Resource::Other;
        }
        facts.bindings[{ set->second, binding }] = kind;
    }
    facts.valid = true;
    return facts;
}

enum class Stage : std::uint32_t
{
    Vertex   = 0,
    Fragment = 4
};

using Expected = std::map<Binding, Resource>;

// A variant's expected shape. Texture t0 is (0,0), t1 (0,1) and the constants (1,0); a variant
// that never reads its constants may have them optimized away, so those are only allowed.
void CheckVariant(const SpirvBytes& shader, Stage stage, const Expected& required, const Expected& optional, bool multisample)
{
    UNSCOPED_INFO(shader.entry << " stage " << static_cast<std::uint32_t>(stage) << " multisample " << multisample);
    const SpirvFacts facts = DecodeSpirv(shader);
    REQUIRE(facts.valid);
    CHECK(facts.hasEntry);
    CHECK(facts.model == static_cast<std::uint32_t>(stage));
    CHECK(facts.multisample == multisample);
    for (const auto& [binding, kind] : required)
    {
        const auto found = facts.bindings.find(binding);
        CHECK(found != facts.bindings.end());
        if (found != facts.bindings.end())
            CHECK(found->second == kind);
    }
    for (const auto& [binding, kind] : facts.bindings)
    {
        const bool wanted = required.count(binding) == 1 || (optional.count(binding) == 1 && optional.at(binding) == kind);
        CHECK(wanted);
    }
}

#endif

#if defined(_WIN32)
using namespace plume;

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
#endif

} // namespace

TEST_CASE("native_vulkan_missing_parts_follow_the_build", "[ctest][native-vulkan]")
{
    const auto  parts    = NativeVulkanMissingParts();
    std::size_t expected = 0;
    expected += kNativeHelperSpirvBuilt ? 0 : 1;
    expected += kNativePresentSpirvBuilt ? 0 : 1;
    expected += kNativeDualPackPinned ? 0 : 1;
    REQUIRE(parts.size() == expected);
    for (const char* part : parts)
    {
        REQUIRE(part != nullptr);
        CHECK(std::string_view(part).find("SPIR-V") != std::string_view::npos);
    }
    UNSCOPED_INFO("a part that the build has is not listed");
    const auto lists = [&](std::string_view name)
    {
        for (const char* part : parts)
            if (std::string_view(part).find(name) != std::string_view::npos)
                return true;
        return false;
    };
    CHECK(lists("helper") == !kNativeHelperSpirvBuilt);
    CHECK(lists("presentation") == !kNativePresentSpirvBuilt);
    CHECK(lists("dual shader pack") == !kNativeDualPackPinned);
    CHECK(!lists("legacy catalog"));
}

TEST_CASE("native_vulkan_refusal_names_each_part", "[ctest][native-vulkan]")
{
    const char* const                  custom[] = { "alpha part", "beta part" };
    const std::span<const char* const> none;

    UNSCOPED_INFO("d3d12 is never refused and an empty list unlocks vulkan");
    CHECK(NativeApiRefusal(NativeApi::D3D12, custom).empty());
    CHECK(NativeApiRefusal(NativeApi::Vulkan, none).empty());
    CHECK(NativeApiRefusal(NativeApi::Invalid, custom).empty());

    UNSCOPED_INFO("a list is named in order, with the way out");
    const std::string refusal = NativeApiRefusal(NativeApi::Vulkan, custom);
    CHECK(refusal == "native_api=vulkan cannot run a guest frame yet. Missing: alpha part; beta part. Use native_api=d3d12.");

    UNSCOPED_INFO("startup stops on the list, and continues with none; the other requirements still come first");
    CHECK(NativeApiStartupError("vulkan", NativeExecutor::Plume, true, custom) == refusal);
    CHECK(NativeApiStartupError("vulkan", NativeExecutor::Plume, true, none).empty());
    CHECK(NativeApiStartupError("vulkan", NativeExecutor::Raw, true, none).find("requires native_executor=plume") != std::string::npos);
    CHECK(NativeApiStartupError("vulkan", NativeExecutor::Plume, false, none).find("requires renderer=native") != std::string::npos);
    CHECK(NativeApiStartupError("d3d12", NativeExecutor::Raw, true, custom).empty());
    CHECK(NativeApiStartupError("metal", NativeExecutor::Plume, true, none).find("'metal'") != std::string::npos);
    LatchNativeApi("d3d12");

    UNSCOPED_INFO("both options together take the Vulkan list");
    CHECK(NativeStartupError("plume", "vulkan", true, custom) == refusal);
    CHECK(NativeStartupError("plume", "vulkan", true, none).empty());
    LatchNativeApi("d3d12");
    LatchNativeExecutor("raw");
}

TEST_CASE("native_shader_format_follows_the_api", "[ctest][native-vulkan]")
{
    CHECK(NativeShaderFormatFor(NativeApi::D3D12) == NativeShaderFormat::Dxil);
    CHECK(NativeShaderFormatFor(NativeApi::Vulkan) == NativeShaderFormat::Spirv);
    CHECK(NativeShaderFormatFor(NativeApi::Invalid) == NativeShaderFormat::Dxil);

    LatchNativeApi("vulkan");
    CHECK(SelectedNativeShaderFormat() == NativeShaderFormat::Spirv);
    LatchNativeApi("d3d12");
    CHECK(SelectedNativeShaderFormat() == NativeShaderFormat::Dxil);

#if defined(_WIN32)
    CHECK(NativePlumeShaderFormatFor(NativeApi::D3D12) == plume::RenderShaderFormat::DXIL);
    CHECK(NativePlumeShaderFormatFor(NativeApi::Vulkan) == plume::RenderShaderFormat::SPIRV);
#endif
}

TEST_CASE("native_variant_artifact_follows_the_loaded_format", "[ctest][native-vulkan]")
{
    const auto bytes = [](std::uint8_t first)
    {
        return std::make_shared<const std::vector<std::uint8_t>>(std::vector<std::uint8_t>{ first, 0, 0, 0 });
    };
    NativeCorpusVariant dxilOnly;
    dxilOnly.dxil = bytes(1);
    NativeCorpusVariant spirvOnly;
    spirvOnly.spirv = bytes(2);
    const NativeCorpusVariant empty{};

    UNSCOPED_INFO("a D3D12 pack answers with its DXIL pointer, a Vulkan pack with its SPIR-V pointer");
    CHECK(NativeCorpusVariantArtifact(dxilOnly).get() == dxilOnly.dxil.get());
    CHECK(NativeCorpusVariantArtifact(spirvOnly).get() == spirvOnly.spirv.get());
    CHECK(!NativeCorpusVariantArtifact(empty));
    UNSCOPED_INFO("a variant holding both gives DXIL, as the D3D12 route always read it");
    NativeCorpusVariant both;
    both.dxil  = bytes(1);
    both.spirv = bytes(2);
    CHECK(NativeCorpusVariantArtifact(both).get() == both.dxil.get());

    NativeGameplayShaderInterface vulkanShader;
    vulkanShader.vertexShaderSpirv = { 1, 2, 3, 4 };
    vulkanShader.pixelShaderSpirv  = { 5, 6, 7, 8 };
    CHECK(NativeShaderIsSpirvOnly(vulkanShader));
    NativeGameplayShaderInterface d3dShader;
    d3dShader.vertexShaderDxil = { 9, 9, 9, 9 };
    CHECK(!NativeShaderIsSpirvOnly(d3dShader));
    CHECK(!NativeShaderIsSpirvOnly(NativeGameplayShaderInterface{}));
}

TEST_CASE("native_legacy_recipe_path_refuses_spirv_by_name", "[ctest][native-vulkan]")
{
    // A snapshot of the size the builder requires, so a build reaches the shader validation.
    const std::vector<std::uint32_t> registers(0x5003, 0);
    NativeGameplayDrawView           view;
    view.registers = registers;
    NativeGameplayDrawTarget target;
    NativeDrawReplayRecipe   recipe;
    std::string              error;

    NativeGameplayShaderInterface vulkanShader;
    vulkanShader.vertexShaderSpirv = { 1, 2, 3, 4 };
    vulkanShader.pixelShaderSpirv  = { 5, 6, 7, 8 };
    NativeGameplayShaderValidationCache cache;

    UNSCOPED_INFO("the builder refuses a SPIR-V interface by name, with and without the cache");
    for (auto* validation : { static_cast<NativeGameplayShaderValidationCache*>(nullptr), &cache })
    {
        error.clear();
        CHECK(!BuildNativeGameplayDrawRecipe(view, vulkanShader, target, recipe, error, validation));
        CHECK(error.starts_with("legacy_catalog_spirv"));
    }

    UNSCOPED_INFO("a DXIL interface is not mistaken for it: it reaches the DXIL validation as before");
    NativeGameplayShaderInterface d3dShader;
    d3dShader.vertexShaderDxil = { 9, 9, 9, 9 };
    error.clear();
    CHECK(!BuildNativeGameplayDrawRecipe(view, d3dShader, target, recipe, error));
    CHECK(error.find("legacy_catalog_spirv") == std::string::npos);
    CHECK(error.find("pinned DXIL") != std::string::npos);
}

TEST_CASE("native_spirv_shader_sets_follow_the_build", "[ctest][native-vulkan]")
{
    UNSCOPED_INFO("the gate's flags are the build's macros, so a set that was not compiled stays listed");
#if defined(REREVVED_NATIVE_HELPER_SPIRV)
    CHECK(kNativeHelperSpirvBuilt);
    // Through the factory's own blob selection: a variant mapped to the wrong bytes fails here.
    using Entry = Expected::value_type;
    const Entry texture0{ Binding{ 0, 0 }, Resource::SampledImage };
    const Entry texture1{ Binding{ 0, 1 }, Resource::SampledImage };
    const Entry constants{ Binding{ 1, 0 }, Resource::UniformBuffer };
    const auto  spirvBytes = [](const NativePlumeHelperBlob& blob, const char* entry)
    {
        return SpirvBytes{ static_cast<const unsigned char*>(blob.data), static_cast<std::size_t>(blob.size), entry };
    };
    const auto vertex = NativePlumeHelperVertexBlob(plume::RenderShaderFormat::SPIRV);
    REQUIRE(vertex.data != nullptr);
    CheckVariant(spirvBytes(vertex, "copy_vs"), Stage::Vertex, {}, {}, false);

    struct PixelCase
    {
        NativePlumeHelperPass pass;
        bool                  multisample;
        const char*           entry;
        Expected              required;
        Expected              optional;
    };

    const PixelCase pixelCases[] = {
        { NativePlumeHelperPass::Copy, false, "copy_ps", { texture0 }, { constants } },
        { NativePlumeHelperPass::Gamma, false, "gamma_ps", { texture0, constants }, {} },
        { NativePlumeHelperPass::FrameResolve, false, "resolve_frame", { texture0, constants }, {} },
        { NativePlumeHelperPass::FrameResolve, true, "resolve_frame", { texture0, constants }, {} },
        { NativePlumeHelperPass::GuestWordColor, false, "resolve_guest_words", { texture0, constants }, {} },
        { NativePlumeHelperPass::GuestWordColor, true, "resolve_guest_words", { texture0, constants }, {} },
        { NativePlumeHelperPass::GuestWordDepth, false, "resolve_guest_words", { texture0, texture1, constants }, {} },
        { NativePlumeHelperPass::GuestWordDepth, true, "resolve_guest_words", { texture0, texture1, constants }, {} },
        { NativePlumeHelperPass::SurfaceDepth, false, "convert_depth", { texture0, constants }, {} },
    };
    // The cases are every variant the factory creates, and no other pass or sample count has one.
    for (const NativePlumeHelperPass pass : { NativePlumeHelperPass::Copy, NativePlumeHelperPass::Gamma, NativePlumeHelperPass::FrameResolve, NativePlumeHelperPass::GuestWordColor, NativePlumeHelperPass::GuestWordDepth, NativePlumeHelperPass::SurfaceDepth })
    {
        for (const bool multisample : { false, true })
        {
            std::size_t listed = 0;
            for (const PixelCase& item : pixelCases)
                listed += item.pass == pass && item.multisample == multisample ? 1 : 0;
            CHECK(listed == (NativePlumeHelperHasVariant(pass, multisample) ? 1U : 0U));
            CHECK((NativePlumeHelperPixelBlob(pass, multisample, plume::RenderShaderFormat::SPIRV).data != nullptr) == NativePlumeHelperHasVariant(pass, multisample));
        }
    }
    for (const PixelCase& item : pixelCases)
    {
        const auto blob = NativePlumeHelperPixelBlob(item.pass, item.multisample, plume::RenderShaderFormat::SPIRV);
        REQUIRE(blob.data != nullptr);
        CheckVariant(spirvBytes(blob, item.entry), Stage::Fragment, item.required, item.optional, item.multisample);
    }
#else
    CHECK(!kNativeHelperSpirvBuilt);
#endif
#if defined(REREVVED_NATIVE_PRESENT_SPIRV)
    CHECK(kNativePresentSpirvBuilt);
    // The present pass keeps its texture at binding 0 and sampler at binding 1 of set 0.
    CheckVariant(Bytes(kNativePresentVertexSpirv, "VSMain"), Stage::Vertex, {}, {}, false);
    CheckVariant(Bytes(kNativePresentPixelSpirv, "PSMain"), Stage::Fragment, { { Binding{ 0, 0 }, Resource::SampledImage }, { Binding{ 0, 1 }, Resource::Sampler } }, {}, false);
    // The overlay pass uses the same set layout; its coordinates are a vertex push constant,
    // not a bound buffer.
    const SpirvBytes immediateVertex = Bytes(kNativeImmediateVertexSpirv, "VSMain");
    CheckVariant(immediateVertex, Stage::Vertex, {}, {}, false);
    CHECK(DecodeSpirv(immediateVertex).pushConstant);
    const SpirvBytes immediatePixel = Bytes(kNativeImmediatePixelSpirv, "PSMain");
    CheckVariant(immediatePixel, Stage::Fragment, { { Binding{ 0, 0 }, Resource::SampledImage }, { Binding{ 0, 1 }, Resource::Sampler } }, {}, false);
    CHECK(!DecodeSpirv(immediatePixel).pushConstant);
#else
    CHECK(!kNativePresentSpirvBuilt);
#endif
    const auto parts = NativeVulkanMissingParts();
    const auto lists = [&](std::string_view what)
    {
        for (const char* part : parts)
        {
            if (std::string_view(part).find(what) != std::string_view::npos)
                return true;
        }
        return false;
    };
    CHECK(lists("helper shaders") == !kNativeHelperSpirvBuilt);
    CHECK(lists("presentation shaders") == !kNativePresentSpirvBuilt);
}

TEST_CASE("native_pack_pin_completeness", "[ctest][native-vulkan]")
{
    const NativePackPin dxil{ "c", "a", "dxc", "p" };
    CHECK(kNativeDualPackPin.Complete() == kNativeDualPackPinned);
    CHECK(dxil.Complete());
    CHECK(!NativePackPin{ "c", "a", "", "p" }.Complete());
}

TEST_CASE("native_present_output_judgement", "[ctest][native-vulkan]")
{
    using Verdict = NativePresentOutputVerdict;
    CHECK(JudgeNativePresentOutput(kGoodShape, 5, 5) == Verdict::Ok);
    CHECK(JudgeNativePresentOutput(kGoodShape, 9, 5) == Verdict::Ok);
    CHECK(JudgeNativePresentOutput(kGoodShape, 4, 5) == Verdict::Incomplete);
    CHECK(JudgeNativePresentOutput(kGoodShape, UINT64_MAX, 5) == Verdict::Lost);

    UNSCOPED_INFO("no value, and the removal sentinel as a value, are never published");
    CHECK(JudgeNativePresentOutput(kGoodShape, 5, 0) == Verdict::Invalid);
    CHECK(JudgeNativePresentOutput(kGoodShape, UINT64_MAX, UINT64_MAX) == Verdict::Invalid);

    UNSCOPED_INFO("each shape field is checked, and a bad shape is invalid even on a lost device");
    auto shape      = kGoodShape;
    shape.texture2D = false;
    CHECK(JudgeNativePresentOutput(shape, UINT64_MAX, 5) == Verdict::Invalid);
    shape               = kGoodShape;
    shape.displayFormat = false;
    CHECK(JudgeNativePresentOutput(shape, 5, 5) == Verdict::Invalid);
    for (auto field : { &NativePresentOutputShape::mipLevels, &NativePresentOutputShape::arraySize, &NativePresentOutputShape::sampleCount })
    {
        shape        = kGoodShape;
        shape.*field = 2;
        CHECK(JudgeNativePresentOutput(shape, 5, 5) == Verdict::Invalid);
    }
    shape       = kGoodShape;
    shape.width = 0;
    CHECK(JudgeNativePresentOutput(shape, 5, 5) == Verdict::Invalid);
    shape        = kGoodShape;
    shape.height = 8193;
    CHECK(JudgeNativePresentOutput(shape, 5, 5) == Verdict::Invalid);
    shape.height = 8192;
    CHECK(JudgeNativePresentOutput(shape, 5, 5) == Verdict::Ok);

    UNSCOPED_INFO("Vulkan readback rows are tight");
    CHECK(NativePresentTightReadbackBytes(1280, 720) == 1280ULL * 720 * 4);
    CHECK(NativePresentTightReadbackBytes(3, 2) == 24);
}

#if defined(_WIN32)
TEST_CASE("native_plume_helpers_spirv_request_is_a_named_missing_part", "[ctest][native-vulkan]")
{
    NoBackendDevice device;
    const auto      spirv = NativePlumeHelpers::Create(device, RenderShaderFormat::SPIRV);
    CHECK(!spirv.object);
    if (kNativeHelperSpirvBuilt)
    {
        UNSCOPED_INFO("with the SPIR-V set built the request goes on to create the first shader, which this device refuses");
        CHECK(spirv.refusal == nullptr);
        CHECK(device.shaders == 1);
        device.shaders = 0;
    }
    else
    {
        REQUIRE(spirv.refusal != nullptr);
        CHECK(std::string(spirv.refusal) == kNativePlumeHelperSpirvMissing);
        CHECK(device.shaders == 0);
    }

    UNSCOPED_INFO("the DXIL request on a device of another backend is refused as before");
    const auto dxil = NativePlumeHelpers::Create(device, RenderShaderFormat::DXIL);
    REQUIRE(dxil.refusal != nullptr);
    CHECK(std::string(dxil.refusal) == "helper device backend");
    CHECK(device.shaders == 0);
}
#endif
