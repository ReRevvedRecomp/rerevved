// The pipeline precache: its key file (identity pinning, damage, round trip), the
// description state, the pinned key layout, the pool on a fake device (adoption, the
// wait for a build in progress, entries the stream thread takes, recording, stop), and
// on a real D3D12 device the frame resources adopting its pipelines and catching a
// pipeline whose first draw describes another.

#include "gpu/d3d12/native_render_frame.h"
#include "gpu/native_texture_footprint.h"
#include "gpu/plume/native_pipeline_precache.h"
#include "gpu/plume/native_plume_copy_recorder.h"
#include "gpu/plume/native_plume_frame_resources.h"
#include "gpu/plume/native_plume_recorder.h"
#include "gpu/present/native_app_drain.h"

#include "native_plume_backend_probe.h"

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace std::chrono_literals;

constexpr const char* kPackHex = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";

NativePipelineKeyFileIdentity PackIdentity(const char* hex = kPackHex)
{
    NativePipelineKeyFileIdentity identity;
    REQUIRE(NativePipelineKeyFileIdentityOf(hex, identity));
    return identity;
}

std::vector<std::uint8_t> Bytes(std::size_t size, std::uint8_t seed)
{
    std::vector<std::uint8_t> bytes(size);
    for (std::size_t at = 0; at < size; ++at)
        bytes[at] = static_cast<std::uint8_t>(seed + at * 7);
    return bytes;
}

std::uint64_t Fnv(std::span<const std::uint8_t> bytes)
{
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const auto byte : bytes)
    {
        hash ^= byte;
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

// A guest draw with state off its defaults in every field the pipeline reads.
NativeDrawReplayRecipe Recipe(std::uint8_t seed, bool depthOnly = false)
{
    NativeDrawReplayRecipe recipe;
    recipe.vertexShaderDxil = Bytes(48, seed);
    if (!depthOnly)
        recipe.pixelShaderDxil = Bytes(40, static_cast<std::uint8_t>(seed + 100));
    recipe.depthOnly                        = depthOnly;
    recipe.width                            = 64;
    recipe.height                           = 64;
    recipe.sampleCount                      = 1;
    recipe.sampleMask                       = 0xFFFFFFFFU;
    recipe.vertexAttributeCount             = 3;
    recipe.textureMask                      = 0b101;
    recipe.rasterizer.cull                  = 2;
    recipe.rasterizer.frontCounterClockwise = true;
    recipe.depth.enabled                    = true;
    recipe.depth.writeEnabled               = true;
    recipe.depth.compare                    = 4;
    recipe.stencil.enabled                  = true;
    recipe.stencil.readMask                 = 0x3F;
    recipe.stencil.front.compare            = 3;
    recipe.stencil.back.pass                = 2;
    recipe.blend.enabled                    = !depthOnly;
    recipe.blend.sourceColor                = NativeDrawReplayBlendFactor::SourceAlpha;
    recipe.blend.destinationColor           = NativeDrawReplayBlendFactor::InverseSourceAlpha;
    recipe.blend.writeMask                  = 0x7;
    recipe.targetFormat                     = NativeDrawReplayTargetFormat::Rgba8;
    return recipe;
}

NativeGraphicsPipelineDesc DescOf(const NativeDrawReplayRecipe& recipe)
{
    std::array<NativeDrawReplayTargetFormat, 4> slots;
    const auto                                  target = NativeRenderFrameDrawTarget(recipe);
    for (std::uint32_t slot = 0; slot < slots.size(); ++slot)
        slots[slot] = NativeRenderFrameSlotFormat(target, slot);
    return MakeNativeGuestPipelineDesc(recipe, static_cast<std::uint32_t>(std::popcount(recipe.textureMask)), slots);
}

NativePipelineKeyEntry EntryOf(const NativeDrawReplayRecipe& recipe)
{
    NativePipelineKeyEntry entry;
    REQUIRE(NativePipelineKeyEntryOf(recipe, NativePipelineShaderIndex{}, plume::RenderShaderFormat::DXIL, entry));
    return entry;
}

// The stream thread's lookup key for an entry whose payloads are inline.
std::vector<std::uint8_t> KeyOf(const NativePipelineKeyEntry& entry)
{
    return NativePipelineLookupKey(entry.vertexBytes, entry.pixelBytes, entry.lookupState);
}

std::filesystem::path FreshFolder(const char* name)
{
    const auto      folder = std::filesystem::temp_directory_path() / std::format("rerevved-{}-{}", name, GetCurrentProcessId());
    std::error_code ignored;
    std::filesystem::remove_all(folder, ignored);
    std::filesystem::create_directories(folder);
    return folder;
}

void WriteFile(const std::filesystem::path& file, std::span<const std::uint8_t> bytes)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

bool SameEntry(const NativePipelineKeyEntry& a, const NativePipelineKeyEntry& b)
{
    return a.order == b.order && a.kind == b.kind && a.depthOnly == b.depthOnly && a.vertex == b.vertex && a.pixel == b.pixel && a.inlineFormat == b.inlineFormat && a.vertexBytes == b.vertexBytes &&
           a.pixelBytes == b.pixelBytes && a.lookupState == b.lookupState && a.descState == b.descState && a.sessions == b.sessions;
}

// A device whose shaders and pipelines are plain objects; pipeline creation may be held
// at a gate so a test can find a build in progress.
class FakeShader final : public plume::RenderShader
{
public:
    void setName(const std::string&) override
    {
    }
};

class FakePipeline final : public plume::RenderPipeline
{
public:
    void setName(const std::string&) override
    {
    }

    plume::RenderPipelineProgram getProgram(const std::string&) const override
    {
        return {};
    }
};

class FakeLayout final : public plume::RenderPipelineLayout
{
};

class FakeDevice final : public plume::RenderDevice
{
public:
    std::atomic<int> shaders{ 0 }, pipelines{ 0 }, entered{ 0 };
    // Pipeline creation waits while held.
    std::mutex              gateMutex;
    std::condition_variable gate;
    bool                    held = false;

    void Hold()
    {
        std::lock_guard lock(gateMutex);
        held = true;
    }

    void Release()
    {
        {
            std::lock_guard lock(gateMutex);
            held = false;
        }
        gate.notify_all();
    }

    void WaitEntered(int count)
    {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (entered.load() < count && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        REQUIRE(entered.load() >= count);
    }

    std::unique_ptr<plume::RenderShader> createShader(const void*, uint64_t, const char*, plume::RenderShaderFormat) override
    {
        ++shaders;
        return std::make_unique<FakeShader>();
    }

    std::unique_ptr<plume::RenderPipeline> createGraphicsPipeline(const plume::RenderGraphicsPipelineDesc&) override
    {
        ++entered;
        std::unique_lock lock(gateMutex);
        gate.wait(lock, [&]
                  {
                      return !held;
                  });
        ++pipelines;
        return std::make_unique<FakePipeline>();
    }

    const plume::RenderDeviceCapabilities& getCapabilities() const override
    {
        return capabilities;
    }

    const plume::RenderDeviceDescription& getDescription() const override
    {
        return description;
    }

    // clang-format off
    std::unique_ptr<plume::RenderDescriptorSet> createDescriptorSet(const plume::RenderDescriptorSetDesc&) override { return nullptr; }
    std::unique_ptr<plume::RenderSampler> createSampler(const plume::RenderSamplerDesc&) override { return nullptr; }
    std::unique_ptr<plume::RenderPipeline> createComputePipeline(const plume::RenderComputePipelineDesc&) override { return nullptr; }
    std::unique_ptr<plume::RenderPipeline> createRaytracingPipeline(const plume::RenderRaytracingPipelineDesc&, const plume::RenderPipeline*) override { return nullptr; }
    std::unique_ptr<plume::RenderCommandQueue> createCommandQueue(plume::RenderCommandListType) override { return nullptr; }
    std::unique_ptr<plume::RenderBuffer> createBuffer(const plume::RenderBufferDesc&) override { return nullptr; }
    std::unique_ptr<plume::RenderTexture> createTexture(const plume::RenderTextureDesc&) override { return nullptr; }
    std::unique_ptr<plume::RenderAccelerationStructure> createAccelerationStructure(const plume::RenderAccelerationStructureDesc&) override { return nullptr; }
    std::unique_ptr<plume::RenderPool> createPool(const plume::RenderPoolDesc&) override { return nullptr; }
    std::unique_ptr<plume::RenderPipelineLayout> createPipelineLayout(const plume::RenderPipelineLayoutDesc&) override { return nullptr; }
    std::unique_ptr<plume::RenderCommandFence> createCommandFence() override { return nullptr; }
    std::unique_ptr<plume::RenderCommandSemaphore> createCommandSemaphore() override { return nullptr; }
    std::unique_ptr<plume::RenderFramebuffer> createFramebuffer(const plume::RenderFramebufferDesc&) override { return nullptr; }
    std::unique_ptr<plume::RenderQueryPool> createQueryPool(uint32_t) override { return nullptr; }
    void setBottomLevelASBuildInfo(plume::RenderBottomLevelASBuildInfo&, const plume::RenderBottomLevelASMesh*, uint32_t, bool, bool) override {}
    void setTopLevelASBuildInfo(plume::RenderTopLevelASBuildInfo&, const plume::RenderTopLevelASInstance*, uint32_t, bool, bool) override {}
    void setShaderBindingTableInfo(plume::RenderShaderBindingTableInfo&, const plume::RenderShaderBindingGroups&, const plume::RenderPipeline*, plume::RenderDescriptorSet**, uint32_t) override {}
    plume::RenderSampleCounts getSampleCountsSupported(plume::RenderFormat) const override { return 0; }
    bool beginCapture() override { return false; }
    bool endCapture() override { return false; }

    // clang-format on

private:
    plume::RenderDeviceCapabilities capabilities;
    plume::RenderDeviceDescription  description;
};

FakeLayout kLayout;

NativePipelinePrecache::LayoutOf AnyLayout()
{
    return [](std::uint32_t)
    {
        return &kLayout;
    };
}

NativePipelinePrecacheOptions BuildOptions(std::uint32_t threads)
{
    NativePipelinePrecacheOptions options;
    options.build   = true;
    options.threads = threads;
    return options;
}

} // namespace

TEST_CASE("native_pipeline_precache_file_round_trip", "[ctest][native-pipeline-precache]")
{
    const auto identity = PackIdentity();
    auto       color    = EntryOf(Recipe(1));
    auto       depth    = EntryOf(Recipe(2, true));
    depth.order         = 1;
    depth.sessions      = 3;
    CHECK(color.inlineFormat == plume::RenderShaderFormat::DXIL);
    CHECK(depth.pixelBytes.empty());
    const std::vector<NativePipelineKeyEntry> entries{ color, depth };

    std::vector<NativePipelineKeyEntry> decoded;
    std::string                         detail;
    REQUIRE(DecodeNativePipelineKeyFile(EncodeNativePipelineKeyFile(identity, entries), identity, decoded, detail) == NativePipelineKeyFileCheck::Valid);
    REQUIRE(decoded.size() == 2);
    CHECK(SameEntry(decoded[0], color));
    CHECK(SameEntry(decoded[1], depth));

    const auto  folder = FreshFolder("pipeline-keys-round-trip");
    const auto  file   = folder / "nested" / kNativePipelineKeyFileName;
    std::string error;
    REQUIRE(SaveNativePipelineKeyFile(file, identity, entries, error));
    CHECK(!std::filesystem::exists(std::filesystem::path(file) += ".tmp"));
    const auto loaded = LoadNativePipelineKeyFile(file, identity);
    CHECK(loaded.status == NativePipelineKeyFileLoad::Loaded);
    REQUIRE(loaded.entries.size() == 2);
    CHECK(SameEntry(loaded.entries[1], depth));
    CHECK(LoadNativePipelineKeyFile(folder / "missing.bin", identity).status == NativePipelineKeyFileLoad::Missing);
    std::filesystem::remove_all(folder);
}

TEST_CASE("native_pipeline_precache_file_identity", "[ctest][native-pipeline-precache]")
{
    const auto                                identity = PackIdentity();
    const std::vector<NativePipelineKeyEntry> entries{ EntryOf(Recipe(1)) };
    std::vector<NativePipelineKeyEntry>       decoded;
    std::string                               detail;

    UNSCOPED_INFO("a file of another shader pack is sound but not used");
    const auto other = PackIdentity("ff112233445566778899aabbccddeeff00112233445566778899aabbccddeeff");
    CHECK(DecodeNativePipelineKeyFile(EncodeNativePipelineKeyFile(other, entries), identity, decoded, detail) == NativePipelineKeyFileCheck::Mismatched);
    CHECK(decoded.empty());
    CHECK(detail == "another shader pack");

    UNSCOPED_INFO("a file of another key layout version is not used");
    auto older          = identity;
    older.layoutVersion = kNativePipelineKeyLayoutVersion + 1;
    CHECK(DecodeNativePipelineKeyFile(EncodeNativePipelineKeyFile(older, entries), identity, decoded, detail) == NativePipelineKeyFileCheck::Mismatched);
    CHECK(decoded.empty());

    UNSCOPED_INFO("a file that does not match is ignored and left in place; a save replaces a recorded one");
    const auto  folder = FreshFolder("pipeline-keys-identity");
    std::string error;
    const auto  recorded = folder / kNativePipelineKeyFileName;
    REQUIRE(SaveNativePipelineKeyFile(recorded, other, entries, error));
    const auto recordedLoad = LoadNativePipelineKeyFile(recorded, identity);
    CHECK(recordedLoad.status == NativePipelineKeyFileLoad::Rejected);
    CHECK(recordedLoad.entries.empty());
    CHECK(std::filesystem::exists(recorded));
    NativePipelinePrecacheOptions options;
    options.record = true;
    NativePipelinePrecache precache(options, {}, identity, {}, {});
    precache.Built(KeyOf(entries[0]), DescOf(Recipe(1)), 1);
    REQUIRE(precache.SaveRecorded(recorded, error));
    const auto replaced = LoadNativePipelineKeyFile(recorded, identity);
    CHECK(replaced.status == NativePipelineKeyFileLoad::Loaded);
    CHECK(replaced.entries.size() == 1);
    std::filesystem::remove_all(folder);
}

TEST_CASE("native_pipeline_precache_file_damage", "[ctest][native-pipeline-precache]")
{
    const auto                                identity = PackIdentity();
    const std::vector<NativePipelineKeyEntry> entries{ EntryOf(Recipe(1)), EntryOf(Recipe(2, true)) };
    const auto                                image = EncodeNativePipelineKeyFile(identity, entries);
    std::vector<NativePipelineKeyEntry>       decoded;
    std::string                               detail;
    const auto                                check = [&](std::span<const std::uint8_t> bytes)
    {
        return DecodeNativePipelineKeyFile(bytes, identity, decoded, detail);
    };

    UNSCOPED_INFO("every truncation is damage, never a shorter set");
    for (std::size_t size = 0; size < image.size(); ++size)
    {
        CAPTURE(size);
        CHECK(check(std::span(image).first(size)) == NativePipelineKeyFileCheck::Corrupt);
        CHECK(decoded.empty());
    }
    UNSCOPED_INFO("a flipped body byte, a trailing byte and a wrong magic are damage");
    auto flipped = image;
    flipped.back() ^= 0x40;
    CHECK(check(flipped) == NativePipelineKeyFileCheck::Corrupt);
    auto longer = image;
    longer.push_back(0);
    CHECK(check(longer) == NativePipelineKeyFileCheck::Corrupt);
    auto magic = image;
    magic[0]   = 'X';
    CHECK(check(magic) == NativePipelineKeyFileCheck::Corrupt);

    UNSCOPED_INFO("a sound envelope around a payload that is not the shader it names is damage");
    auto renamed = entries;
    renamed[0].vertex[0] ^= 1;
    CHECK(check(EncodeNativePipelineKeyFile(identity, renamed)) == NativePipelineKeyFileCheck::Corrupt);
    UNSCOPED_INFO("so is a description state of the wrong length");
    auto badDesc = entries;
    badDesc[0].descState.pop_back();
    CHECK(check(EncodeNativePipelineKeyFile(identity, badDesc)) == NativePipelineKeyFileCheck::Corrupt);

    UNSCOPED_INFO("a damaged file loads as no entries and is left in place");
    const auto folder = FreshFolder("pipeline-keys-damage");
    const auto file   = folder / kNativePipelineKeyFileName;
    WriteFile(file, std::span(image).first(image.size() / 2));
    const auto loaded = LoadNativePipelineKeyFile(file, identity);
    CHECK(loaded.status == NativePipelineKeyFileLoad::Rejected);
    CHECK(loaded.entries.empty());
    CHECK(std::filesystem::exists(file));
    std::filesystem::remove_all(folder);
}

TEST_CASE("native_pipeline_precache_entry_ranges", "[ctest][native-pipeline-precache]")
{
    // A file whose envelope and hash are sound can still carry values no guest draw has. Each
    // such entry is dropped and counted; the file and its other entries stand.
    const auto                                                                                  identity = PackIdentity();
    const auto                                                                                  good     = EntryOf(Recipe(1));
    const std::vector<std::pair<const char*, std::function<void(NativeGraphicsPipelineDesc&)>>> breaks{
        { "cull", [](auto& d)
          {
              d.cull = 7;
          } },
        { "attributes", [](auto& d)
          {
              d.vertexAttributeCount = 100000;
          } },
        { "textures", [](auto& d)
          {
              d.textureCount = 33;
          } },
        { "samples", [](auto& d)
          {
              d.sampleCount = 3;
          } },
        { "depth compare", [](auto& d)
          {
              d.depthCompare = 0;
          } },
        { "stencil compare", [](auto& d)
          {
              d.stencilFront.compare = 9;
          } },
        { "stencil op", [](auto& d)
          {
              d.stencilBack.pass = 0;
          } },
        { "write mask", [](auto& d)
          {
              d.blend.writeMask = 0x1F;
          } },
        { "extra write mask", [](auto& d)
          {
              d.extraTargets[1].blend.writeMask = 0x10;
          } },
        { "blend factor", [](auto& d)
          {
              d.blend.sourceColor = static_cast<NativeDrawReplayBlendFactor>(40);
          } },
        { "target format", [](auto& d)
          {
              d.targetFormats[0] = static_cast<NativeDrawReplayTargetFormat>(200);
          } },
        { "extra targets", [](auto& d)
          {
              d.extraTargetCount = 4;
          } },
        { "render targets", [](auto& d)
          {
              d.renderTargetCount = 5;
          } },
        { "depth-only flag", [](auto& d)
          {
              d.noPixelStage = true;
          } },
    };
    for (const auto& [name, change] : breaks)
    {
        CAPTURE(name);
        auto desc = DescOf(Recipe(2));
        change(desc);
        auto bad = EntryOf(Recipe(2));
        bad.descState.clear();
        AppendNativePipelineDescState(bad.descState, desc);
        std::vector<NativePipelineKeyEntry>       decoded;
        std::string                               detail;
        std::size_t                               rejected = 0;
        const std::vector<NativePipelineKeyEntry> entries{ good, bad };
        REQUIRE(DecodeNativePipelineKeyFile(EncodeNativePipelineKeyFile(identity, entries), identity, decoded, detail, &rejected) == NativePipelineKeyFileCheck::Valid);
        CHECK(rejected == 1);
        REQUIRE(decoded.size() == 1);
        CHECK(SameEntry(decoded[0], good));
    }

    UNSCOPED_INFO("the load result counts what it dropped");
    auto desc = DescOf(Recipe(2));
    desc.cull = 3;
    auto bad  = EntryOf(Recipe(2));
    bad.descState.clear();
    AppendNativePipelineDescState(bad.descState, desc);
    const auto                                folder = FreshFolder("pipeline-keys-ranges");
    const auto                                file   = folder / kNativePipelineKeyFileName;
    std::string                               error;
    const std::vector<NativePipelineKeyEntry> entries{ bad, good };
    REQUIRE(SaveNativePipelineKeyFile(file, identity, entries, error));
    const auto loaded = LoadNativePipelineKeyFile(file, identity);
    CHECK(loaded.status == NativePipelineKeyFileLoad::Loaded);
    CHECK(loaded.rejectedEntries == 1);
    CHECK(loaded.entries.size() == 1);
    CHECK(std::filesystem::exists(file));
    std::filesystem::remove_all(folder);
}

TEST_CASE("native_pipeline_precache_spirv_payloads", "[ctest][native-pipeline-precache]")
{
    // Inline SPIR-V that vkCreateShaderModule would refuse is dropped and counted; the file and
    // its sound entries stand.
    const auto identity = PackIdentity();
    const auto spirv    = [](std::size_t size, bool magic)
    {
        auto bytes = Bytes(size, 3);
        if (magic)
        {
            const std::uint32_t word = 0x07230203U;
            std::memcpy(bytes.data(), &word, sizeof(word));
        }
        return bytes;
    };
    const auto entryOf = [&](std::vector<std::uint8_t> vertex)
    {
        auto recipe             = Recipe(1);
        recipe.vertexShaderDxil = std::move(vertex);
        recipe.pixelShaderDxil  = spirv(40, true);
        NativePipelineKeyEntry entry;
        REQUIRE(NativePipelineKeyEntryOf(recipe, NativePipelineShaderIndex{}, plume::RenderShaderFormat::SPIRV, entry));
        return entry;
    };
    const std::vector<NativePipelineKeyEntry> entries{ entryOf(spirv(48, true)), entryOf(spirv(50, true)), entryOf(spirv(48, false)), entryOf(spirv(16, true)) };
    std::vector<NativePipelineKeyEntry>       decoded;
    std::string                               detail;
    std::size_t                               rejected = 0;
    REQUIRE(DecodeNativePipelineKeyFile(EncodeNativePipelineKeyFile(identity, entries), identity, decoded, detail, &rejected) == NativePipelineKeyFileCheck::Valid);
    CHECK(rejected == 3);
    REQUIRE(decoded.size() == 1);
    CHECK(SameEntry(decoded[0], entries[0]));
}

TEST_CASE("native_pipeline_precache_load_caps", "[ctest][native-pipeline-precache]")
{
    const auto identity = PackIdentity();

    UNSCOPED_INFO("a file keeps its first entries up to the cap and counts the rest");
    {
        const std::vector<NativePipelineKeyEntry> entries(kMaxNativePipelineKeyEntries + 3, EntryOf(Recipe(1)));
        std::vector<NativePipelineKeyEntry>       decoded;
        std::string                               detail;
        std::size_t                               rejected = 0, overCap = 0;
        REQUIRE(DecodeNativePipelineKeyFile(EncodeNativePipelineKeyFile(identity, entries), identity, decoded, detail, &rejected, &overCap) == NativePipelineKeyFileCheck::Valid);
        CHECK(decoded.size() == kMaxNativePipelineKeyEntries);
        CHECK(overCap == 3);
        CHECK(rejected == 0);
    }

    UNSCOPED_INFO("many entries naming one shader pair hold its bytes once, and shader bytes limit nothing");
    {
        std::vector<NativePipelineKeyEntry> entries;
        for (int variant = 0; variant < 40; ++variant)
        {
            auto recipe            = Recipe(1);
            recipe.blend.writeMask = static_cast<std::uint8_t>(variant % 16);
            recipe.rasterizer.cull = static_cast<std::uint32_t>(variant / 16);
            entries.push_back(EntryOf(recipe));
        }
        const auto other = EntryOf(Recipe(2));
        entries.push_back(other);
        const auto pairBytes = entries[0].vertexBytes.size() + entries[0].pixelBytes.size();
        auto       options   = BuildOptions(1);
        // Shader bytes counted past the former 256 MiB total limit nothing: every entry builds.
        options.shaderBytesPreloadForTest = std::uint64_t(512) << 20;
        NativePipelinePrecache precache(options, {}, identity, entries, {});
        CHECK(precache.Stats().entries == 41);
        CHECK(precache.Stats().shaderBytes == (std::uint64_t(512) << 20) + pairBytes + other.vertexBytes.size() + other.pixelBytes.size());
        FakeDevice device;
        precache.Start(device, AnyLayout());
        REQUIRE(precache.WaitFinished(std::chrono::steady_clock::now() + 10s));
        CHECK(precache.Stats().created == 41);
        NativePlumePrecachedPipeline taken;
        UNSCOPED_INFO("each key is found by its full lookup key");
        CHECK(precache.Take(KeyOf(other), taken));
        CHECK(precache.Take(KeyOf(entries[17]), taken));
    }
}

TEST_CASE("native_pipeline_precache_desc_state", "[ctest][native-pipeline-precache]")
{
    for (const bool depthOnly : { false, true })
    {
        CAPTURE(depthOnly);
        const auto                recipe = Recipe(5, depthOnly);
        const auto                desc   = DescOf(recipe);
        std::vector<std::uint8_t> state;
        AppendNativePipelineDescState(state, desc);
        NativeGraphicsPipelineDesc decoded;
        REQUIRE(DecodeNativePipelineDescState(state, decoded) == NativePipelineDescStateCheck::Valid);
        CHECK(decoded.vertexShader.empty());
        decoded.vertexShader = desc.vertexShader;
        decoded.pixelShader  = desc.pixelShader;
        UNSCOPED_INFO("the decoded description makes the very pipeline the draw describes");
        CHECK(NativePlumePipelineKey(decoded) == NativePlumePipelineKey(desc));

        auto shorter = state;
        shorter.pop_back();
        CHECK(DecodeNativePipelineDescState(shorter, decoded) == NativePipelineDescStateCheck::Malformed);
        auto longer = state;
        longer.push_back(0);
        CHECK(DecodeNativePipelineDescState(longer, decoded) == NativePipelineDescStateCheck::Malformed);
        auto badBool = state;
        badBool[0]   = 2;
        CHECK(DecodeNativePipelineDescState(badBool, decoded) == NativePipelineDescStateCheck::OutOfRange);
    }
}

TEST_CASE("native_pipeline_precache_key_layout", "[ctest][native-pipeline-precache]")
{
    // Pins the lookup state and description encoding of a fixed draw as the shared functions
    // give them; native_plume_executor_pipeline_key_gpu pins what the executor passes. A change
    // here changes what a key file means: bump kNativePipelineKeyLayoutVersion.
    const auto color = EntryOf(Recipe(9));
    const auto depth = EntryOf(Recipe(9, true));
    CHECK(kNativePipelineKeyLayoutVersion == 1);
    CHECK(std::format("{:016X}/{}", Fnv(color.lookupState), color.lookupState.size()) == "41CD4AF9FC332AAA/54");
    CHECK(std::format("{:016X}/{}", Fnv(color.descState), color.descState.size()) == "8F745E0093E207D9/101");
    CHECK(std::format("{:016X}/{}", Fnv(depth.lookupState), depth.lookupState.size()) == "B996352B869ECDB8/54");
    CHECK(std::format("{:016X}/{}", Fnv(depth.descState), depth.descState.size()) == "103918482C9705D1/101");
    UNSCOPED_INFO("the lookup key is the vertex run and the pixel run, each after its u64 size, then the state");
    const auto key = KeyOf(color);
    REQUIRE(key.size() == 16 + color.vertexBytes.size() + color.pixelBytes.size() + color.lookupState.size());
    std::uint64_t size = 0;
    std::memcpy(&size, key.data(), 8);
    CHECK(size == color.vertexBytes.size());
    std::span<const std::uint8_t> vertex, pixel, state;
    REQUIRE(SplitNativePipelineLookupKey(key, vertex, pixel, state));
    CHECK(std::ranges::equal(vertex, color.vertexBytes));
    CHECK(std::ranges::equal(pixel, color.pixelBytes));
    CHECK(std::ranges::equal(state, color.lookupState));
    const auto depthKey = KeyOf(depth);
    REQUIRE(SplitNativePipelineLookupKey(depthKey, vertex, pixel, state));
    CHECK(pixel.empty());
    CHECK(state.back() == 1);
}

TEST_CASE("native_pipeline_precache_merge_and_threads", "[ctest][native-pipeline-precache]")
{
    const auto                                a = EntryOf(Recipe(1)), b = EntryOf(Recipe(2)), c = EntryOf(Recipe(3));
    const std::vector<NativePipelineKeyEntry> shipped{ a, b }, recorded{ b, c, a };
    const auto                                merged = MergeNativePipelineKeyEntries(shipped, recorded);
    REQUIRE(merged.size() == 3);
    CHECK(SameEntry(merged[0], a));
    CHECK(SameEntry(merged[1], b));
    CHECK(SameEntry(merged[2], c));

    CHECK(NativePipelinePrecacheThreads(2, 16) == 2);
    CHECK(NativePipelinePrecacheThreads(0, 16) == 1);
    CHECK(NativePipelinePrecacheThreads(9, 16) == 4);
    CHECK(NativePipelinePrecacheThreads(4, 4) == 2);
    CHECK(NativePipelinePrecacheThreads(2, 1) == 1);
}

namespace
{

// Holds a key file's lock on another thread until released.
struct HeldKeyFileLock
{
    std::mutex              mutex;
    std::condition_variable changed;
    bool                    held = false, release = false;
    std::thread             holder;

    explicit HeldKeyFileLock(const std::filesystem::path& file)
    {
        holder = std::thread([this, file]
                             {
                                 const NativePipelineKeyFileLock lock(file, 5s);
                                 std::unique_lock                guard(mutex);
                                 held = lock.Held();
                                 changed.notify_all();
                                 changed.wait(guard, [&]
                                              {
                                                  return release;
                                              });
                             });
        std::unique_lock guard(mutex);
        changed.wait(guard, [&]
                     {
                         return held;
                     });
    }

    ~HeldKeyFileLock()
    {
        {
            std::lock_guard guard(mutex);
            release = true;
        }
        changed.notify_all();
        holder.join();
    }
};

} // namespace

TEST_CASE("native_pipeline_precache_save_merge", "[ctest][native-pipeline-precache]")
{
    // Instances save to one file in turn under its lock, each keeping the keys the others
    // wrote. A save that cannot get the lock, read the file or replace it gives up and leaves
    // the file as it was, with no other file beside it.
    const auto                    identity = PackIdentity();
    const auto                    folder   = FreshFolder("pipeline-keys-save-merge");
    const auto                    file     = folder / kNativePipelineKeyFileName;
    NativePipelinePrecacheOptions options;
    options.record               = true;
    const auto             first = EntryOf(Recipe(1)), second = EntryOf(Recipe(2)), third = EntryOf(Recipe(3));
    NativePipelinePrecache a(options, {}, identity, {}, {});
    NativePipelinePrecache b(options, {}, identity, {}, {});
    a.Built(KeyOf(first), DescOf(Recipe(1)), 1);
    b.Built(KeyOf(second), DescOf(Recipe(2)), 1);
    std::string error;
    REQUIRE(a.SaveRecorded(file, error));
    REQUIRE(b.SaveRecorded(file, error));
    auto loaded = LoadNativePipelineKeyFile(file, identity);
    REQUIRE(loaded.entries.size() == 2);
    CHECK(loaded.entries[0].lookupState == first.lookupState);
    CHECK(loaded.entries[1].lookupState == second.lookupState);
    CHECK(loaded.entries[1].order == 1);
    const auto count = [&]
    {
        return LoadNativePipelineKeyFile(file, identity).entries.size();
    };
    const auto alone = [&]
    {
        for (const auto& item : std::filesystem::directory_iterator(folder))
            if (item.path() != file)
                return false;
        return true;
    };
    b.Built(KeyOf(third), DescOf(Recipe(3)), 1);

    UNSCOPED_INFO("a writer that does not get the lock in time gives up");
    {
        const HeldKeyFileLock held(file);
        CHECK(!b.SaveRecorded(file, error, 100ms));
        CHECK(error.find("too long") != std::string::npos);
    }
    CHECK(count() == 2);

    UNSCOPED_INFO("an unreadable file stops the save rather than writing a union without it");
    {
        const HANDLE locked = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(locked != INVALID_HANDLE_VALUE);
        CHECK(!b.SaveRecorded(file, error));
        CHECK(error.find("could not be read") != std::string::npos);
        CloseHandle(locked);
    }
    CHECK(count() == 2);

    UNSCOPED_INFO("a file that reads but cannot be replaced fails the save and stays whole");
    {
        // Read sharing without delete sharing: the file loads, the rename over it fails.
        const HANDLE held = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(held != INVALID_HANDLE_VALUE);
        CHECK(!b.SaveRecorded(file, error));
        CHECK(error.find("could not replace") != std::string::npos);
        CloseHandle(held);
    }
    CHECK(count() == 2);
    CHECK(alone());

    UNSCOPED_INFO("with nothing in the way the save adds its keys");
    REQUIRE(b.SaveRecorded(file, error));
    CHECK(count() == 3);
    CHECK(alone());
    std::filesystem::remove_all(folder);
}

TEST_CASE("native_pipeline_precache_close_deadline", "[ctest][native-pipeline-precache]")
{
    // A closing session's save waits for the key file's lock at most a second and at most half
    // of what is left of the close, so a close whose lock is held elsewhere still finishes in time.
    CHECK(NativePipelineKeySaveWait(std::chrono::steady_clock::time_point{} + 5s, std::chrono::steady_clock::time_point{}) == 1000ms);
    CHECK(NativePipelineKeySaveWait(std::chrono::steady_clock::time_point{} + 400ms, std::chrono::steady_clock::time_point{}) == 200ms);
    CHECK(NativePipelineKeySaveWait(std::chrono::steady_clock::time_point{}, std::chrono::steady_clock::time_point{} + 1s) == 0ms);

    const auto                    identity = PackIdentity();
    const auto                    folder   = FreshFolder("pipeline-keys-close");
    const auto                    file     = folder / kNativePipelineKeyFileName;
    NativePipelinePrecacheOptions options;
    options.record = true;
    NativePipelinePrecache precache(options, {}, identity, {}, {});
    precache.Built(KeyOf(EntryOf(Recipe(1))), DescOf(Recipe(1)), 1);
    const HeldKeyFileLock held(file);
    for (const auto budget : { std::chrono::milliseconds(5000), std::chrono::milliseconds(400) })
    {
        CAPTURE(budget.count());
        // As NativeAppSession closes: the drain's deadline bounds the save inside its shutdown.
        NativeAppDrain drain;
        REQUIRE(drain.Start([](OperationDeadline&)
                            {
                            },
                            []
                            {
                            },
                            OperationDeadline::After(budget)));
        const auto  begin = std::chrono::steady_clock::now();
        bool        saved = true;
        std::string error;
        const bool  drained = drain.Run([&]
                                        {
                                           saved = precache.SaveRecorded(file, error, NativePipelineKeySaveWait(drain.GetCompletion().deadline.Expiry()));
                                        },
                                        [](OperationDeadline&)
                                        {
                                           return true;
                                        });
        CHECK(!saved);
        CHECK(drained);
        CHECK(std::chrono::steady_clock::now() - begin < budget);
    }
    CHECK(!std::filesystem::exists(file));
    std::filesystem::remove_all(folder);
}

TEST_CASE("native_pipeline_precache_pool", "[ctest][native-pipeline-precache]")
{
    const auto identity = PackIdentity();
    FakeDevice device;

    SECTION("every entry is built once and the stream thread adopts each")
    {
        std::vector<NativePipelineKeyEntry> shipped{ EntryOf(Recipe(1)), EntryOf(Recipe(2)), EntryOf(Recipe(3, true)) };
        // A recorded copy of a shipped entry adds nothing.
        std::vector<NativePipelineKeyEntry> recorded{ shipped[1] };
        NativePipelinePrecache              precache(BuildOptions(2), {}, identity, shipped, recorded);
        CHECK(precache.Stats().entries == 3);
        precache.Start(device, AnyLayout());
        REQUIRE(precache.WaitFinished(std::chrono::steady_clock::now() + 10s));
        auto stats = precache.Stats();
        CHECK(stats.created == 3);
        CHECK(stats.failures == 0);
        CHECK(stats.unresolved == 0);
        CHECK(device.pipelines.load() == 3);
        UNSCOPED_INFO("a depth-only entry creates no pixel shader");
        CHECK(device.shaders.load() == 5);

        std::vector<std::vector<std::uint8_t>> adopted;
        precache.Drain([&](std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& pipeline)
                       {
                           CHECK(pipeline.pipeline != nullptr);
                           CHECK(!pipeline.check.empty());
                           adopted.emplace_back(key.begin(), key.end());
                           return adopted.size() != 3;
                       });
        REQUIRE(adopted.size() == 3);
        for (const auto& entry : shipped)
            CHECK(std::ranges::count(adopted, KeyOf(entry)) == 1);
        stats = precache.Stats();
        CHECK(stats.adopted == 2);
        CHECK(stats.duplicates == 1);
        UNSCOPED_INFO("a key already handed over is not handed again");
        NativePlumePrecachedPipeline again;
        CHECK(!precache.Take(KeyOf(shipped[0]), again));
    }

    SECTION("a draw that needs a pipeline still building waits for it")
    {
        const std::vector<NativePipelineKeyEntry> shipped{ EntryOf(Recipe(1)) };
        NativePipelinePrecache                    precache(BuildOptions(1), {}, identity, shipped, {});
        device.Hold();
        precache.Start(device, AnyLayout());
        device.WaitEntered(1);
        std::thread                  release([&]
                                             {
                                std::this_thread::sleep_for(50ms);
                                device.Release();
                                             });
        NativePlumePrecachedPipeline taken;
        const bool                   got = precache.Take(KeyOf(shipped[0]), taken);
        release.join();
        REQUIRE(got);
        CHECK(taken.pipeline != nullptr);
        const auto stats = precache.Stats();
        CHECK(stats.waits == 1);
        CHECK(stats.waitNs > 0);
        CHECK(stats.adopted == 1);
        UNSCOPED_INFO("what the stream thread took is not drained again");
        int drained = 0;
        precache.Drain([&](auto, auto&)
                       {
                           ++drained;
                           return true;
                       });
        CHECK(drained == 0);
    }

    SECTION("a queued entry the stream thread reaches first is built there, not twice")
    {
        const std::vector<NativePipelineKeyEntry> shipped{ EntryOf(Recipe(1)), EntryOf(Recipe(2)) };
        NativePipelinePrecache                    precache(BuildOptions(1), {}, identity, shipped, {});
        device.Hold();
        precache.Start(device, AnyLayout());
        device.WaitEntered(1);
        NativePlumePrecachedPipeline taken;
        CHECK(!precache.Take(KeyOf(shipped[1]), taken));
        device.Release();
        REQUIRE(precache.WaitFinished(std::chrono::steady_clock::now() + 10s));
        const auto stats = precache.Stats();
        CHECK(stats.taken == 1);
        CHECK(stats.created == 1);
        CHECK(device.pipelines.load() == 1);
    }

    SECTION("an unknown key is counted, and with recording on the build is noted once")
    {
        auto options                 = BuildOptions(1);
        options.record               = true;
        const auto             known = EntryOf(Recipe(1));
        const auto             loose = EntryOf(Recipe(2));
        const auto             old   = EntryOf(Recipe(3));
        NativePipelinePrecache precache(options, {}, identity, { known }, { old });
        precache.Start(device, AnyLayout());
        REQUIRE(precache.WaitFinished(std::chrono::steady_clock::now() + 10s));

        NativePlumePrecachedPipeline taken;
        CHECK(!precache.Take(KeyOf(loose), taken));
        CHECK(precache.Stats().unknown == 1);
        const auto recipe = Recipe(2);
        const auto desc   = DescOf(recipe);
        precache.Built(KeyOf(loose), desc, 1000);
        precache.Built(KeyOf(loose), desc, 1000);
        UNSCOPED_INFO("a key of the set is never recorded again");
        precache.Built(KeyOf(known), DescOf(Recipe(1)), 1000);
        UNSCOPED_INFO("nor a key whose runs are not the description's shaders");
        auto helper         = desc;
        helper.vertexShader = known.vertexBytes;
        precache.Built(KeyOf(loose), helper, 1000);
        CHECK(precache.Stats().recorded == 1);

        const auto recorded = precache.RecordedEntries();
        REQUIRE(recorded.size() == 2);
        CHECK(SameEntry(recorded[0], old));
        auto expected  = loose;
        expected.order = 1;
        CHECK(SameEntry(recorded[1], expected));

        const auto  folder = FreshFolder("pipeline-keys-record");
        const auto  file   = folder / kNativePipelineKeyFileName;
        std::string error;
        REQUIRE(precache.SaveRecorded(file, error));
        const auto loaded = LoadNativePipelineKeyFile(file, identity);
        REQUIRE(loaded.entries.size() == 2);
        CHECK(SameEntry(loaded.entries[1], expected));
        std::filesystem::remove_all(folder);

        UNSCOPED_INFO("the next session builds both saved keys without a shipped list");
        NativePipelinePrecache next(options, {}, identity, {}, loaded.entries);
        next.Start(device, AnyLayout());
        REQUIRE(next.WaitFinished(std::chrono::steady_clock::now() + 10s));
        REQUIRE(next.Stats().created == 2);
        NativePlumePrecachedPipeline ready;
        REQUIRE(next.Take(KeyOf(loose), ready));
        CHECK(ready.pipeline != nullptr);
        CHECK(next.Stats().unknown == 0);
        CHECK(next.Stats().recorded == 0);
    }

    SECTION("with recording off nothing is noted")
    {
        NativePipelinePrecache precache(BuildOptions(1), {}, identity, {}, {});
        precache.Start(device, AnyLayout());
        precache.Built(KeyOf(EntryOf(Recipe(2))), DescOf(Recipe(2)), 1000);
        CHECK(precache.RecordedEntries().empty());
        CHECK(precache.Stats().finished);
    }

    SECTION("with building off no pool starts and recording keeps the earlier entries")
    {
        NativePipelinePrecacheOptions options;
        options.record             = true;
        const auto             old = EntryOf(Recipe(3));
        NativePipelinePrecache precache(options, {}, identity, { EntryOf(Recipe(1)) }, { old });
        CHECK(precache.Stats().entries == 0);
        precache.Start(device, AnyLayout());
        CHECK(device.entered.load() == 0);
        CHECK(precache.Stats().finished);
        REQUIRE(precache.RecordedEntries().size() == 1);
    }

    SECTION("a refusal is a result, a failed layout skips its entries")
    {
        auto refused              = Recipe(1);
        refused.sampleCount       = 4;
        refused.sampleMask        = 1;
        const auto entry          = EntryOf(refused);
        auto       skippedRecipe  = Recipe(2);
        skippedRecipe.textureMask = 0b1111;
        NativePipelinePrecache precache(BuildOptions(2), {}, identity, { entry, EntryOf(skippedRecipe) }, {});
        precache.Start(device,
                       [](std::uint32_t textures) -> const plume::RenderPipelineLayout*
                       {
                           return textures == 4 ? nullptr : &kLayout;
                       });
        REQUIRE(precache.WaitFinished(std::chrono::steady_clock::now() + 10s));
        const auto stats = precache.Stats();
        CHECK(stats.skipped == 1);
        CHECK(stats.refusals == 1);
        CHECK(stats.created == 0);
        CHECK(device.entered.load() == 0);
        int refusals = 0;
        precache.Drain([&](auto, NativePlumePrecachedPipeline& pipeline)
                       {
                           refusals += pipeline.pipeline == nullptr && pipeline.refusal != nullptr;
                           return true;
                       });
        CHECK(refusals == 1);
    }

    SECTION("a pool whose threads do not start leaves every build to the stream thread")
    {
        const std::vector<NativePipelineKeyEntry> shipped{ EntryOf(Recipe(1)), EntryOf(Recipe(2)) };
        auto                                      options = BuildOptions(2);
        options.threadStartLimitForTest                   = 0;
        NativePipelinePrecache precache(options, {}, identity, shipped, {});
        precache.Start(device, AnyLayout());
        CHECK(precache.WaitFinished(std::chrono::steady_clock::now()));
        CHECK(precache.Stats().skipped == 2);
        NativePlumePrecachedPipeline taken;
        CHECK(!precache.Take(KeyOf(shipped[0]), taken));
        CHECK(device.entered.load() == 0);

        UNSCOPED_INFO("one thread of two is enough to build the set");
        options.threadStartLimitForTest = 1;
        NativePipelinePrecache partial(options, {}, identity, shipped, {});
        partial.Start(device, AnyLayout());
        REQUIRE(partial.WaitFinished(std::chrono::steady_clock::now() + 10s));
        CHECK(partial.Stats().created == 2);
    }

    SECTION("an inline payload of another format is not built")
    {
        auto entry         = EntryOf(Recipe(1));
        entry.inlineFormat = plume::RenderShaderFormat::SPIRV;
        NativePipelinePrecache precache(BuildOptions(1), {}, identity, { entry }, {});
        CHECK(precache.Stats().unresolved == 1);
        precache.Start(device, AnyLayout());
        CHECK(precache.Stats().finished);
        CHECK(device.entered.load() == 0);
    }

    SECTION("stop waits for a build in progress and drops what was never adopted")
    {
        const std::vector<NativePipelineKeyEntry> shipped{ EntryOf(Recipe(1)), EntryOf(Recipe(2)), EntryOf(Recipe(3)) };
        NativePipelinePrecache                    precache(BuildOptions(1), {}, identity, shipped, {});
        device.Hold();
        precache.Start(device, AnyLayout());
        device.WaitEntered(1);
        std::thread release([&]
                            {
                                std::this_thread::sleep_for(50ms);
                                device.Release();
                            });
        precache.Stop();
        release.join();
        CHECK(device.pipelines.load() == 1);
        CHECK(!precache.WaitFinished(std::chrono::steady_clock::now()));
        int drained = 0;
        precache.Drain([&](auto, auto&)
                       {
                           ++drained;
                           return true;
                       });
        CHECK(drained == 0);
        precache.Stop();
    }
}

namespace
{

bool CompileShader(const char* source, const char* target, std::vector<std::uint8_t>& bytes)
{
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const auto                       hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", target, 0, 0, &code, &errors);
    if (FAILED(hr))
        return false;
    const auto* data = static_cast<const std::uint8_t*>(code->GetBufferPointer());
    bytes.assign(data, data + code->GetBufferSize());
    return true;
}

} // namespace

TEST_CASE("native_pipeline_precache_adoption_gpu", "[ctest][native-pipeline-precache][native_gpu][timeout-180]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    auto iface = plume::CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    auto queue = device->createCommandQueue(plume::RenderCommandListType::DIRECT);
    REQUIRE(queue);
    auto created = NativePlumeFrameResources::Create(*device, *queue, {});
    REQUIRE(created.object);
    auto& resources = *created.object;

    auto recipe                 = Recipe(1);
    recipe.depth.enabled        = false;
    recipe.depth.writeEnabled   = false;
    recipe.stencil.enabled      = false;
    recipe.textureMask          = 0;
    recipe.vertexAttributeCount = 0;
    REQUIRE(CompileShader("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }", "vs_5_1", recipe.vertexShaderDxil));
    REQUIRE(CompileShader("float4 main(float4 position : SV_Position) : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }", "ps_5_1", recipe.pixelShaderDxil));
    auto other            = recipe;
    other.blend.writeMask = 0x3;
    const auto entry      = EntryOf(recipe);
    const auto otherEntry = EntryOf(other);
    const auto key        = KeyOf(entry);
    const auto otherKey   = KeyOf(otherEntry);
    // A file entry that claims other's key but describes recipe's pipeline: its first draw must catch it.
    auto lying        = entry;
    lying.lookupState = otherEntry.lookupState;

    auto options   = BuildOptions(2);
    options.record = true;
    NativePipelinePrecache precache(options, {}, PackIdentity(), { entry, lying }, {});
    precache.Start(*device, [&](std::uint32_t textures)
                   {
                       return resources.Layout(textures);
                   });
    REQUIRE(precache.WaitFinished(std::chrono::steady_clock::now() + 60s));
    CHECK(precache.Stats().created == 2);
    resources.SetPipelineSource(&precache);
    precache.Drain([&](std::span<const std::uint8_t> k, NativePlumePrecachedPipeline& pipeline)
                   {
                       return resources.AdoptPipeline(k, pipeline);
                   });
    CHECK(resources.Stats().pipelinesAdopted == 2);

    int        described = 0;
    const auto describe  = [&](const NativeDrawReplayRecipe& draw)
    {
        return [&described, &draw]
        {
            ++described;
            return DescOf(draw);
        };
    };
    UNSCOPED_INFO("the first draw of an adopted pipeline checks it and creates nothing");
    const auto first = resources.AddPipeline(key, describe(recipe));
    REQUIRE(first.id != kNativeRecordNone);
    CHECK(described == 1);
    CHECK(resources.Stats().pipelinesCreated == 0);
    const auto again = resources.AddPipeline(key, describe(recipe));
    CHECK(again.id == first.id);
    CHECK(described == 1);

    UNSCOPED_INFO("an adopted pipeline whose first draw describes another is built again");
    const auto rebuilt = resources.AddPipeline(otherKey, describe(other));
    REQUIRE(rebuilt.id != kNativeRecordNone);
    CHECK(rebuilt.id != first.id);
    CHECK(resources.Stats().adoptedMismatches == 1);
    CHECK(resources.Stats().pipelinesCreated == 1);
    CHECK(precache.Stats().mismatches == 1);
    CHECK(resources.AddPipeline(otherKey, describe(other)).id == rebuilt.id);

    UNSCOPED_INFO("a key already held refuses a second pipeline");
    NativePlumePrecachedPipeline duplicate;
    duplicate.refusal = "test";
    CHECK(!resources.AdoptPipeline(key, duplicate));

    UNSCOPED_INFO("a miss outside the set is built by the stream thread and recorded");
    auto loose            = recipe;
    loose.blend.writeMask = 0x1;
    const auto looseEntry = EntryOf(loose);
    const auto missed     = resources.AddPipeline(KeyOf(looseEntry), describe(loose));
    REQUIRE(missed.id != kNativeRecordNone);
    CHECK(resources.Stats().pipelinesCreated == 2);
    CHECK(precache.Stats().unknown == 1);
    const auto recorded = precache.RecordedEntries();
    REQUIRE(recorded.size() == 1);
    CHECK(recorded[0].lookupState == looseEntry.lookupState);
    CHECK(recorded[0].descState == looseEntry.descState);

    resources.SetPipelineSource(nullptr);
    precache.Stop();
}

TEST_CASE("native_pipeline_precache_render_gpu", "[ctest][native-pipeline-precache][native_gpu][timeout-180]")
{
    // The stream draws with adopted pipelines while the pool is still building others, and each
    // key's draw shows its own pixel shader's color, so an object adopted under the wrong key,
    // or one the pool and the stream both touched, shows in the image.
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    auto iface = plume::CreateD3D12Interface();
    REQUIRE(iface);
    auto device = iface->createDevice();
    REQUIRE(device);
    auto queue = device->createCommandQueue(plume::RenderCommandListType::DIRECT);
    REQUIRE(queue);
    auto created = NativePlumeFrameResources::Create(*device, *queue, {});
    REQUIRE(created.object);
    auto&                   resources = *created.object;
    constexpr std::uint32_t kSize = 16, kCount = 24;

    std::vector<NativeDrawReplayRecipe>    recipes(kCount);
    std::vector<std::vector<std::uint8_t>> keys;
    std::vector<NativePipelineKeyEntry>    entries;
    std::vector<std::uint8_t>              vertex;
    REQUIRE(CompileShader("float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }", "vs_5_1", vertex));
    const auto color = [](std::uint32_t index)
    {
        return std::array<std::uint8_t, 4>{ std::uint8_t(index * 10), std::uint8_t(255 - index * 10), 51, 255 };
    };
    for (std::uint32_t index = 0; index < kCount; ++index)
    {
        auto& recipe         = recipes[index];
        recipe               = Recipe(1);
        recipe.depth.enabled = recipe.depth.writeEnabled = recipe.stencil.enabled = recipe.blend.enabled = false;
        recipe.blend.writeMask                                                                           = 0x0F;
        recipe.rasterizer.cull                                                                           = 0;
        recipe.textureMask                                                                               = 0;
        recipe.vertexAttributeCount                                                                      = 0;
        recipe.width = recipe.height = kSize;
        recipe.vertexShaderDxil      = vertex;
        const auto rgb               = color(index);
        REQUIRE(CompileShader(std::format("float4 main(float4 position : SV_Position) : SV_Target {{ return float4({}.0 / 255.0, {}.0 / 255.0, 51.0 / 255.0, 1.0); }}", rgb[0], rgb[1]).c_str(), "ps_5_1", recipe.pixelShaderDxil));
        entries.push_back(EntryOf(recipe));
        keys.push_back(KeyOf(entries.back()));
    }

    std::uint64_t     fenceValue = 0;
    NativeTextureDesc colorDesc;
    colorDesc.width         = kSize;
    colorDesc.height        = kSize;
    colorDesc.format        = NativeTextureFormat::Rgba8;
    colorDesc.usage         = kNativeTextureColorTarget | kNativeTextureCopySource;
    colorDesc.initialUse    = NativeTextureInitialUse::ColorTarget;
    colorDesc.hasClearColor = true;

    // A 16-pixel row needs padding on devices without unrestricted copy pitch.
    std::vector<NativeTextureFootprint> footprints;
    std::uint64_t                       readbackBytes = 0;
    REQUIRE(NativeTextureFootprints(colorDesc, 0, 1, 0, footprints, readbackBytes) == nullptr);
    const auto& layout = footprints.front().layout;
    REQUIRE(layout.rowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0);
    auto readback = device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(readbackBytes));
    REQUIRE(readback);

    // Draws key's pipeline over a fresh target and returns the texels that are not index's color.
    const auto render = [&](std::uint32_t index, bool& adoptedHit)
    {
        const auto before = resources.Stats();
        const auto added  = resources.AddPipeline(keys[index], [&]
                                                  {
                                                     return DescOf(recipes[index]);
                                                  });
        REQUIRE(added.id != kNativeRecordNone);
        adoptedHit = resources.Stats().pipelinesCreated == before.pipelinesCreated;
        resources.BeginBatch(fenceValue);
        auto target = resources.TakeTexture(colorDesc, fenceValue);
        REQUIRE(target.texture);
        const auto     set = resources.AddTarget({ 1, { target.texture.get() }, nullptr });
        NativeDrawPlan draw;
        draw.indexed       = false;
        draw.textureCount  = 0;
        draw.plumePipeline = added.id;
        draw.target        = set.id;
        draw.viewport      = { 0.0F, 0.0F, float(kSize), float(kSize), 0.0F, 1.0F };
        draw.scissor       = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
        NativePlumeFrameRecorder recorder(resources, queue->createCommandList());
        NativePlumeCopyRecorder  copies(recorder.CommandList());
        recorder.Begin();
        recorder.Transition(draw.target, true, false);
        recorder.BindTarget(draw.target, false);
        recorder.SetViewport(draw.viewport);
        recorder.SetScissor(draw.scissor);
        recorder.SetLayout(0);
        recorder.SetPipeline(draw);
        recorder.Draw(draw);
        copies.TransitionTexture({ target.texture.get() }, NativeTextureUse::ColorTarget, NativeTextureUse::CopySource);
        copies.CopyTextureToBuffer({ { target.texture.get() }, { readback.get() }, layout, 0, 0, 0 });
        recorder.End();
        auto        fence = device->createCommandFence();
        const auto* list  = recorder.List();
        REQUIRE(queue->executeCommandListsChecked(&list, 1, nullptr, 0, nullptr, 0, fence.get()).status == plume::RenderSubmitStatus::SUBMITTED);
        REQUIRE(queue->waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == plume::RenderWaitStatus::SIGNALED);
        ++fenceValue;
        resources.EndBatch(fenceValue);
        const auto* texels = static_cast<const std::uint8_t*>(readback->map());
        REQUIRE(texels);
        const auto  expected = color(index);
        std::size_t wrong    = 0;
        for (std::size_t y = 0; y < kSize; ++y)
        {
            const auto* row = texels + layout.offset + y * layout.rowPitch;
            for (std::size_t x = 0; x < kSize; ++x)
                wrong += std::memcmp(row + x * expected.size(), expected.data(), expected.size()) != 0;
        }
        readback->unmap();
        REQUIRE(resources.ReturnTexture(colorDesc, target.texture, fenceValue));
        resources.Reclaim(fenceValue);
        return wrong;
    };

    // The pool's thread parks mid-build at entry parkAt, its shader objects made and its pipeline
    // not, until parkAt moves; so each draw below runs while the pool is still building.
    std::mutex              parkMutex;
    std::condition_variable parkChanged;
    int                     parkAt = 1, heldAt = -1;
    auto                    options = BuildOptions(1);
    options.midBuildForTest         = [&](std::size_t index)
    {
        std::unique_lock lock(parkMutex);
        if (int(index) != parkAt)
            return;
        heldAt = int(index);
        parkChanged.notify_all();
        parkChanged.wait(lock, [&]
                         {
                             return parkAt != int(index);
                         });
    };
    const auto parkNext = [&](int next)
    {
        std::lock_guard lock(parkMutex);
        parkAt = next;
        parkChanged.notify_all();
    };
    const auto waitHeld = [&](int index)
    {
        std::unique_lock lock(parkMutex);
        return parkChanged.wait_for(lock, 30s, [&]
                                    {
                                        return heldAt == index;
                                    });
    };
    const auto stillHeld = [&](int index)
    {
        std::lock_guard lock(parkMutex);
        return heldAt == index && parkAt == index;
    };
    NativePipelinePrecache precache(options, {}, PackIdentity(), entries, {});

    // Declared after the precache, so a failed check releases the thread before the precache joins it.
    struct Release
    {
        std::function<void()> run;

        ~Release()
        {
            run();
        }
    } release{ [&]
               {
                   parkNext(-1);
               } };

    resources.SetPipelineSource(&precache);
    precache.Start(*device, [&](std::uint32_t textures)
                   {
                       return resources.Layout(textures);
                   });
    const auto drain = [&]
    {
        precache.Drain([&](std::span<const std::uint8_t> key, NativePlumePrecachedPipeline& pipeline)
                       {
                           return resources.AdoptPipeline(key, pipeline);
                       });
    };
    REQUIRE(waitHeld(1));

    UNSCOPED_INFO("with the pool mid-build of entry 1, the stream adopts entry 0 and draws with it");
    drain();
    CHECK(resources.Stats().pipelinesAdopted == 1);
    bool adoptedHit = false;
    CHECK(render(0, adoptedHit) == 0);
    CHECK(adoptedHit);
    UNSCOPED_INFO("an entry still queued is built by the stream itself, and draws its own color");
    CHECK(render(7, adoptedHit) == 0);
    CHECK(!adoptedHit);
    CHECK(precache.Stats().taken == 1);
    CHECK(stillHeld(1));

    UNSCOPED_INFO("with the pool mid-build of entry 12, the stream draws entries 1 to 11 with the pipelines it built");
    parkNext(12);
    REQUIRE(waitHeld(12));
    drain();
    for (std::uint32_t index = 1; index < 12; ++index)
    {
        if (index == 7)
            continue;
        CAPTURE(index);
        CHECK(render(index, adoptedHit) == 0);
        CHECK(adoptedHit);
    }
    CHECK(stillHeld(12));
    CHECK(!precache.Stats().finished);

    UNSCOPED_INFO("released, the pool builds the rest while the stream adopts and draws each key in turn");
    parkNext(-1);
    for (std::uint32_t index = 12; index < kCount; ++index)
    {
        CAPTURE(index);
        drain();
        CHECK(render(index, adoptedHit) == 0);
    }
    REQUIRE(precache.WaitFinished(std::chrono::steady_clock::now() + 60s));
    UNSCOPED_INFO("every key drew its own color; nothing adopted was wrong, failed or built twice");
    const auto pool = precache.Stats();
    CHECK(pool.failures == 0);
    CHECK(pool.mismatches == 0);
    CHECK(resources.Stats().adoptedMismatches == 0);
    CHECK(pool.created + pool.taken == kCount);
    CHECK(resources.Stats().pipelinesCreated == pool.taken);
    resources.SetPipelineSource(nullptr);
    precache.Stop();
}
