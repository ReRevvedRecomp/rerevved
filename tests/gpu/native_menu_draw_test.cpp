#include "gpu/d3d12/native_menu_draw.h"
#include "manual_cases.hpp"

#include <algorithm>
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <iostream>
#include <toml++/toml.hpp>

using namespace rerevved::gpu;

namespace
{

std::vector<std::uint8_t> read(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    const auto    size = std::filesystem::file_size(path);
    UNSCOPED_INFO("fixture byte bound");
    REQUIRE(size <= 16U * 1024U * 1024U);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    UNSCOPED_INFO(path.string());
    REQUIRE(bool(file.read(reinterpret_cast<char*>(bytes.data()), bytes.size())));
    return bytes;
}

std::vector<std::uint32_t> words(const std::vector<std::uint8_t>& bytes)
{
    UNSCOPED_INFO("fixture word alignment");
    REQUIRE(bytes.size() % 4 == 0);
    std::vector<std::uint32_t> result(bytes.size() / 4);
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = bytes[i * 4] | (std::uint32_t(bytes[i * 4 + 1]) << 8) |
                    (std::uint32_t(bytes[i * 4 + 2]) << 16) | (std::uint32_t(bytes[i * 4 + 3]) << 24);
    return result;
}

void geometry()
{
    std::vector<std::uint32_t> registers(0x5003);
    registers[0x48BE]                        = 0x4003;
    registers[0x48BF]                        = 0x1000001A;
    const std::vector<std::uint8_t> vertices = {
        0, 2, 0xFF, 0xFF, 0xFF, 0, 0x80, 0, 0, 2, 0xFF, 0xFF, 0xFF, 0, 0x80, 0, 0, 2, 0xFF, 0xFF, 0xFF, 0, 0x80, 0
    };
    std::vector<std::uint8_t> indices = { 0, 0, 0, 2, 0, 1 };
    NativeMenuDrawView        view;
    view.registers        = registers;
    view.vertexShaderHash = 0x11213E38D7154104ULL;
    view.pixelShaderHash  = 0x3A92D78FE55C7B83ULL;
    view.vertexGuestBase  = 0x4000;
    view.vertexBytes      = vertices;
    view.indexBytes       = indices;
    view.indexCount       = 3;
    NativeDrawReplayRecipe recipe;
    std::string            error;
    UNSCOPED_INFO(error);
    REQUIRE(DecodeNativeMenuDrawGeometry(view, recipe, error));
    auto decoded = words(recipe.vertexData);
    UNSCOPED_INFO("big endian indices");
    REQUIRE(recipe.indices == std::vector<std::uint32_t>{ 0, 2, 1 });
    UNSCOPED_INFO("signed vertex pair without destination swizzle");
    REQUIRE((decoded[0] == std::bit_cast<std::uint32_t>(-1.0F) &&
             decoded[1] == std::bit_cast<std::uint32_t>(2.0F)));
    UNSCOPED_INFO("packed normalized vertex color");
    REQUIRE((decoded[5] == std::bit_cast<std::uint32_t>(128.0F / 255.0F) &&
             decoded[7] == std::bit_cast<std::uint32_t>(1.0F)));
    indices[5] = 3;
    UNSCOPED_INFO("out of range geometry rejected");
    REQUIRE(!DecodeNativeMenuDrawGeometry(view, recipe, error));
    indices[5] = 1;
    registers[0x48BF] ^= 1;
    UNSCOPED_INFO("foreign fetch endian rejected");
    REQUIRE(!DecodeNativeMenuDrawGeometry(view, recipe, error));
    registers[0x48BF] ^= 1;
    view.indexed    = false;
    view.indexBytes = {};
    UNSCOPED_INFO(error);
    REQUIRE(DecodeNativeMenuDrawGeometry(view, recipe, error));
    UNSCOPED_INFO("nonindexed triangle sequence");
    REQUIRE(recipe.indices == std::vector<std::uint32_t>{ 0, 1, 2 });
    NativeMenuShaders shaders;
    UNSCOPED_INFO("unverified guest shader rejected");
    REQUIRE(!BuildNativeMenuDrawRecipe(view, shaders, recipe, error));
    registers[0x48BE] = registers[0x48BF] = 0;
    view.guestSourceVertices              = true;
    UNSCOPED_INFO("CPU source geometry does not require an uploaded fetch descriptor");
    REQUIRE(DecodeNativeMenuDrawGeometry(view, recipe, error));
    view.indexed    = true;
    view.indexBytes = indices;
    indices[5]      = 3;
    UNSCOPED_INFO("CPU source indices remain bounded by owned vertex bytes");
    REQUIRE(!DecodeNativeMenuDrawGeometry(view, recipe, error));
    std::vector<std::uint8_t> movieVertices(80);
    view.vertexShaderHash = 0xC33871A8CFA8967AULL;
    view.pixelShaderHash  = 0xA8D1E41B3FBB2D15ULL;
    view.vertexBytes      = movieVertices;
    view.indexBytes       = {};
    view.indexed          = false;
    view.primitive        = 6;
    view.indexCount       = 4;
    UNSCOPED_INFO("four-vertex movie strip admitted");
    REQUIRE(DecodeNativeMenuDrawGeometry(view, recipe, error));
    UNSCOPED_INFO("movie strip preserves alternating winding");
    REQUIRE(recipe.indices == std::vector<std::uint32_t>{ 0, 1, 2, 2, 1, 3 });
    view.primitive = 4;
    UNSCOPED_INFO("movie list topology rejected");
    REQUIRE(!DecodeNativeMenuDrawGeometry(view, recipe, error));
}

void fixture(const std::filesystem::path& root, const NativeMenuShaders& shaders)
{
    const auto             table     = toml::parse_file((root / "view.toml").string());
    auto                   registers = words(read(root / "registers.bin"));
    const auto             vs        = words(read(root / "vertex.ucode.bin"));
    const auto             ps        = words(read(root / "pixel.ucode.bin"));
    const auto             vertices  = read(root / "vertex-fetch.bin");
    const auto             indices   = read(root / "guest-indices.bin");
    NativeDrawReplayRecipe expected;
    std::string            error;
    UNSCOPED_INFO(error);
    REQUIRE(LoadNativeDrawReplayRecipe(root / "frame.toml", expected, error));
    NativeMenuDrawView view;
    view.registers        = registers;
    view.vertexMicrocode  = vs;
    view.pixelMicrocode   = ps;
    view.vertexShaderHash = expected.vertexShaderHash;
    view.pixelShaderHash  = expected.pixelShaderHash;
    view.vertexGuestBase  = registers[0x48BE] & ~3U;
    view.vertexBytes      = vertices;
    view.indexBytes       = indices;
    view.primitive        = table["primitive"].value_or(4U);
    view.indexCount       = table["requested_count"].value_or(expected.indexCount);
    view.indexed          = table["indexed"].value_or(true);
    view.indexEndian      = static_cast<std::uint32_t>(table["index_endian"].value_or(1));
    view.indexFormat      = static_cast<std::uint32_t>(table["index_format"].value_or(0));
    for (std::size_t i = 0; i < view.textures.size(); ++i)
        view.textures[i] = &expected.textures[i];
    view.sampler = &expected.sampler;
    NativeDrawReplayRecipe actual;
    UNSCOPED_INFO(root.string() + ": " + error);
    REQUIRE(BuildNativeMenuDrawRecipe(view, shaders, actual, error));
    UNSCOPED_INFO(root.string() + " geometry matches independently prepared bytes");
    REQUIRE((actual.vertexData == expected.vertexData && actual.indices == expected.indices));
    UNSCOPED_INFO(root.string() + " constant bytes");
    REQUIRE((actual.vertexConstants == expected.vertexConstants && actual.pixelConstants == expected.pixelConstants &&
             actual.sharedConstants == expected.sharedConstants));
    UNSCOPED_INFO(root.string() + " shader bytes");
    REQUIRE((actual.vertexShaderDxil == expected.vertexShaderDxil && actual.pixelShaderDxil == expected.pixelShaderDxil));
    UNSCOPED_INFO(root.string() + " input layout and masks");
    REQUIRE((actual.vertexStrideBytes == expected.vertexStrideBytes && actual.vertexAttributeCount == expected.vertexAttributeCount &&
             actual.sampleMask == expected.sampleMask && actual.textureMask == expected.textureMask));
    for (std::size_t slot = 0; slot < expected.textures.size(); ++slot)
    {
        UNSCOPED_INFO(root.string() + " ordered texture payload and mapping");
        REQUIRE((actual.textures[slot].bytes == expected.textures[slot].bytes &&
                 actual.textures[slot].width == expected.textures[slot].width &&
                 actual.textures[slot].height == expected.textures[slot].height &&
                 actual.textures[slot].format == expected.textures[slot].format &&
                 actual.textures[slot].swizzle == expected.textures[slot].swizzle));
    }
    UNSCOPED_INFO(root.string() + " viewport and scissor");
    REQUIRE((actual.viewport.x == expected.viewport.x && actual.viewport.y == expected.viewport.y &&
             actual.viewport.width == expected.viewport.width && actual.viewport.height == expected.viewport.height &&
             actual.viewport.minDepth == expected.viewport.minDepth && actual.viewport.maxDepth == expected.viewport.maxDepth &&
             actual.scissor.left == expected.scissor.left && actual.scissor.top == expected.scissor.top &&
             actual.scissor.right == expected.scissor.right && actual.scissor.bottom == expected.scissor.bottom));
    UNSCOPED_INFO(root.string() + " depth, rasterizer and blend state");
    REQUIRE((actual.depth.enabled == expected.depth.enabled && actual.depth.writeEnabled == expected.depth.writeEnabled &&
             actual.depth.compare == expected.depth.compare && actual.rasterizer.cull == expected.rasterizer.cull &&
             actual.rasterizer.frontCounterClockwise == expected.rasterizer.frontCounterClockwise &&
             actual.blend.enabled == expected.blend.enabled &&
             actual.blend.sourceColor == expected.blend.sourceColor && actual.blend.destinationColor == expected.blend.destinationColor &&
             actual.blend.sourceAlpha == expected.blend.sourceAlpha && actual.blend.destinationAlpha == expected.blend.destinationAlpha &&
             actual.blend.colorOp == expected.blend.colorOp && actual.blend.alphaOp == expected.blend.alphaOp));
    UNSCOPED_INFO("native clears have no captured attachments");
    REQUIRE((actual.initialSample0.empty() && actual.initialSample1.empty() && actual.depth.initialSamples.empty()));
    if (!actual.depth.enabled && view.primitive != 6)
    {
        const auto colorControl = registers[0x2202];
        registers[0x2202]       = 0x87000004U;
        UNSCOPED_INFO("menu disabled alpha test");
        REQUIRE(BuildNativeMenuDrawRecipe(view, shaders, actual, error));
        registers[0x2202] = 0x87000007U;
        UNSCOPED_INFO("copyright disabled alpha test");
        REQUIRE(BuildNativeMenuDrawRecipe(view, shaders, actual, error));
        registers[0x2202] |= 8;
        UNSCOPED_INFO("enabled UI alpha test rejected");
        REQUIRE(!BuildNativeMenuDrawRecipe(view, shaders, actual, error));
        registers[0x2202]       = colorControl;
        const auto depthControl = registers[0x2200];
        registers[0x2200]       = 0x24F00770U;
        UNSCOPED_INFO("menu disabled stencil test");
        REQUIRE(BuildNativeMenuDrawRecipe(view, shaders, actual, error));
        registers[0x2200] = 0x24F00270U;
        UNSCOPED_INFO("loading disabled stencil test");
        REQUIRE(BuildNativeMenuDrawRecipe(view, shaders, actual, error));
        registers[0x2200] |= 1;
        UNSCOPED_INFO("enabled UI stencil test rejected");
        REQUIRE(!BuildNativeMenuDrawRecipe(view, shaders, actual, error));
        registers[0x2200] = depthControl;
    }
}

// The captured initial clear event is the only input that satisfies the
// validator's pinned shader and geometry digests, so its register rules are
// checked against the saved event set under `root`.
void initialClear(const std::filesystem::path& root)
{
    const auto  table   = toml::parse_file((root / "events.toml").string());
    const auto* records = table["events"].as_array();
    UNSCOPED_INFO("frame event metadata");
    REQUIRE((records && !records->empty() && records->size() <= 1024));
    for (const auto& record : *records)
    {
        const auto path     = root / record.value_or(std::string{});
        const auto metadata = toml::parse_file((path / "event.toml").string());
        const auto integer  = [&](const char* key)
        {
            return metadata[key].value_or(std::int64_t{});
        };
        const auto hash = [&](const char* key)
        {
            return std::stoull(metadata[key].value_or(std::string{ "0" }), nullptr, 16);
        };
        const auto optional = [&](const char* name)
        {
            return std::filesystem::exists(path / name) ? read(path / name) : std::vector<std::uint8_t>{};
        };
        if (integer("kind") != 0 || !metadata["host_issued"].value_or(false) || integer("primitive_type") != 8)
            continue;
        const auto vertexBytes = optional("vertex-fetch.bin");
        if (vertexBytes.size() != 84)
            continue;
        auto               clearRegisters = words(read(path / "registers.bin"));
        const auto         vertexUcode    = words(optional("vertex.ucode.bin"));
        const auto         pixelUcode     = words(optional("pixel.ucode.bin"));
        const auto         indexBytes     = optional("guest-indices.bin");
        NativeMenuDrawView clearView;
        clearView.registers        = clearRegisters;
        clearView.vertexMicrocode  = vertexUcode;
        clearView.pixelMicrocode   = pixelUcode;
        clearView.vertexShaderHash = hash("vertex_hash");
        clearView.pixelShaderHash  = hash("pixel_hash");
        clearView.vertexBytes      = vertexBytes;
        clearView.indexBytes       = indexBytes;
        clearView.vertexGuestBase  = static_cast<std::uint32_t>(integer("vertex_base"));
        clearView.indexCount       = static_cast<std::uint32_t>(integer("index_count"));
        clearView.indexed          = metadata["indexed"].value_or(false);
        clearView.indexFormat      = static_cast<std::uint32_t>(integer("index_format"));
        clearView.indexEndian      = static_cast<std::uint32_t>(integer("index_endian"));
        const auto   expectedAlpha = table["clear_alpha"].value_or(0U);
        std::uint8_t clearAlpha    = 0;
        std::string  error;
        clearRegisters[0x2203] = 0x05;
        UNSCOPED_INFO("gameplay hierarchical-depth clear retains black/far clear alpha: " + error);
        REQUIRE((ValidateNativeMenuInitialClear(clearView, clearAlpha, error) && clearAlpha == expectedAlpha));
        clearRegisters[0x2203] = 0x25;
        UNSCOPED_INFO("unknown hierarchical-depth clear rejected");
        REQUIRE(!ValidateNativeMenuInitialClear(clearView, clearAlpha, error));
        clearRegisters[0x2203] = 0x05;
        clearRegisters[0x2200] &= ~4U;
        UNSCOPED_INFO("gameplay clear without depth writes rejected");
        REQUIRE(!ValidateNativeMenuInitialClear(clearView, clearAlpha, error));
        std::cout << "verified the initial clear register rules\n";
        return;
    }
    FAIL("the event set has no host-issued rectangle-list draw with 84 vertex bytes");
}

} // namespace

TEST_CASE("native_menu_draw", "[ctest][native-menu-draw]")
{
    geometry();
}

// Verifies saved menu draw fixtures: native-menu-draw.fixtures <fixture root> <shader root>.
TEST_CASE("native_menu_draw_fixtures", "[.][manual][native-menu-draw]")
{
    auto& args = rerevved::tests::CurrentManualArgv();
    if (args.argc() == 0)
    {
        SKIP("pass the fixture and shader roots through --helper native-menu-draw.fixtures");
    }
    UNSCOPED_INFO("optional arguments: fixture root, shader root");
    REQUIRE(args.argc() == 2);
    NativeMenuShaders shaders;
    std::string       error;
    UNSCOPED_INFO(error);
    REQUIRE(LoadNativeMenuShaders(args.argv()[2], shaders, error));
    unsigned count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(args.argv()[1]))
        if (entry.is_directory() && std::filesystem::exists(entry.path() / "view.toml"))
        {
            fixture(entry.path(), shaders);
            ++count;
        }
    UNSCOPED_INFO("fixture set must be nonempty");
    REQUIRE(count != 0);
    initialClear(std::filesystem::path(args.argv()[1]) / "events");
    std::cout << "verified " << count << " draw fixtures\n";
}

REREVVED_MANUAL_HELPER(nativeMenuDrawFixtures, "native-menu-draw.fixtures", "native_menu_draw_fixtures")
