#include "native_corpus_fixture.h"

#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/shader_resource_literals.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

using namespace rerevved::gpu;
using namespace corpus_fixture;

namespace
{

using Words = std::vector<std::uint32_t>;

std::string wordDigest(const Words& words)
{
    std::string bytes(words.size() * 4, '\0');
    for (std::size_t i = 0; i < words.size(); ++i)
        for (std::size_t byte = 0; byte < 4; ++byte)
            bytes[i * 4 + byte] = static_cast<char>(words[i] >> (byte * 8));
    return rex::crypto::sha256(bytes);
}

Words wordsOf(const Bytes& bytes)
{
    Words words(bytes.size() / 4);
    for (std::size_t i = 0; i < words.size(); ++i)
        words[i] = (std::uint32_t(bytes[i * 4]) << 24) | (std::uint32_t(bytes[i * 4 + 1]) << 16) | (std::uint32_t(bytes[i * 4 + 2]) << 8) | bytes[i * 4 + 3];
    return words;
}

void storeBE32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value)
{
    for (unsigned c = 0; c < 4; ++c)
        bytes[offset + c] = static_cast<std::uint8_t>(value >> (24 - c * 8));
}

std::uint32_t word(const std::vector<std::uint8_t>& bytes, std::size_t offset)
{
    std::uint32_t value;
    std::memcpy(&value, bytes.data() + offset, 4);
    return value;
}

void commonState(std::vector<std::uint32_t>& registers)
{
    registers[0x2000] = 0x0A010280;
    registers[0x2002] = 0x530;
    registers[0x200F] = 0x20002000;
    registers[0x2082] = 0x02D00280;
    registers[0x2100] = 0xFFFFFF;
    registers[0x2104] = 0xF;
    registers[0x210F] = 0x44200000;
    registers[0x2110] = 0x44200000;
    registers[0x2111] = 0xC3B40000;
    registers[0x2112] = 0x43B40000;
    registers[0x2113] = 0x3F800000;
    registers[0x2204] = 0x80000;
    registers[0x2205] = 0x18002;
    registers[0x2206] = 0x43F;
    registers[0x2208] = 4;
    registers[0x2302] = 4;
    registers[0x2307] = 0xFF000;
    registers[0x2308] = 0xFF100;
}

std::string binding(std::uint32_t slot, std::uint32_t index, const char* dimension)
{
    return "{ slot = " + std::to_string(slot) + ", descriptor_index = " + std::to_string(index) + ", dimension = \"" + dimension + "\" }";
}

// The stages the draw cases use: one input, a centroid pair of pixel variants.
PackSpec baseSpec()
{
    PackSpec spec;
    spec.psRequirements = replaceText(spec.psRequirements, "inputs = [0, 3]", "inputs = [0]");
    spec.psVariants     = { { textBytes("PSXX"), {} }, { textBytes("PSCC"), { 0 } } };
    return spec;
}

// Sparse guest memory for the production literal reader: virtual words and
// physical blocks.
struct Guest
{
    struct Region
    {
        std::uint64_t             address;
        bool                      physical;
        std::vector<std::uint8_t> bytes;
    };

    std::vector<Region> regions;

    void put(std::uint64_t address, bool physical, std::vector<std::uint8_t> bytes)
    {
        regions.push_back({ address, physical, std::move(bytes) });
    }

    void word(std::uint64_t address, std::uint32_t value)
    {
        std::vector<std::uint8_t> bytes(4);
        storeBE32(bytes, 0, value);
        put(address, false, std::move(bytes));
    }

    gd::ReadMemory reader() const
    {
        return [this](std::uint64_t address, std::uint64_t size, bool physical) -> std::vector<std::uint8_t>
        {
            std::vector<std::uint8_t> out(size, 0);
            for (std::uint64_t i = 0; i < size; ++i)
            {
                bool found = false;
                for (auto it = regions.rbegin(); it != regions.rend() && !found; ++it)
                    if (it->physical == physical && address + i >= it->address && address + i - it->address < it->bytes.size())
                    {
                        out[i] = it->bytes[address + i - it->address];
                        found  = true;
                    }
                if (!found)
                    throw std::runtime_error("unmapped");
            }
            return out;
        };
    }
};

// One resource record of a shader object: its first float4 in the unified
// constant file and the dwords loaded there.
struct Literal
{
    std::uint16_t first;
    Words         values;
};

// A shader object whose stage header names a literal table listing `literals`,
// with each record's values in physical memory after the resource base.
void addShader(Guest& guest, std::uint32_t object, bool pixel, const std::vector<Literal>& literals)
{
    const std::uint32_t header = object + (pixel ? 40U : 872U), base = pixel ? 0x2000U : 0x1000U, tableBytes = std::uint32_t(literals.size() * 8 + 8);
    guest.word(object + (pixel ? 24U : 32U), base);
    guest.word(header + 20, 0xE0);
    std::vector<std::uint8_t> table(20 + tableBytes, 0), block;
    storeBE32(table, 16, tableBytes);
    for (std::size_t i = 0; i < literals.size(); ++i)
    {
        storeBE32(table, 20 + i * 8, std::uint32_t(literals[i].first) << 16 | std::uint32_t(literals[i].values.size()));
        storeBE32(table, 24 + i * 8, std::uint32_t(block.size()));
        for (const auto value : literals[i].values)
        {
            block.resize(block.size() + 4);
            storeBE32(block, block.size() - 4, value);
        }
    }
    guest.put(header + 0xE0, false, std::move(table));
    guest.put(base, true, std::move(block));
}

// A vertex fetch of the stream: destination, swizzle, format, and the full
// fetch's stride in dwords (zero for a mini fetch) and offset in dwords.
std::array<std::uint32_t, 3> fetchWords(std::uint32_t destination, std::uint32_t swizzle, std::uint32_t format, std::uint32_t flagsHigh, std::uint32_t stride, std::uint32_t offset, bool condition = false)
{
    return { (1U << 19) | (destination << 12), swizzle | (format << 16) | flagsHigh, stride | (offset << 8) | (std::uint32_t(condition) << 31) };
}

constexpr std::uint32_t kNotNormalized = 1U << 13, kPredicated = 1U << 31, kMini = 1U << 30;

// Everything a draw's view points at stays alive in the case. The vertex stage
// runs without a declaration, so the resolver keeps the live words at the fetch
// sites, as it does for words an earlier draw patched.
struct Case
{
    PackSpec                                    spec;
    std::filesystem::path                       root = freshRoot("rerevved-corpus-draw");
    std::unique_ptr<NativeCorpusPack>           pack;
    gd::SolidDrawInputs                         inputs;
    gd::CorpusVertexIdentity                    identity;
    Bytes                                       live;
    std::array<std::array<std::uint32_t, 3>, 3> fetches{ { fetchWords(1, kXyzw, 37, kNotNormalized, 3, 0),
                                                           fetchWords(2, 4U | 5U << 3 | 2U << 6 | 7U << 9, 6, kPredicated, 3, 2, true),
                                                           fetchWords(3, kXyzw, 6, kMini, 0, 2) } };
    // One PS input in register 0, which the vertex record (register 3) is
    // retargeted to.
    Words         pixelInputs{ 0x050 };
    std::uint32_t psProgram = 0, psContext = 4, psInterpolators = 0;
    bool          hasPixel = true;

    std::vector<std::uint32_t>                registers = std::vector<std::uint32_t>(0x5003);
    std::vector<std::uint8_t>                 vertices  = std::vector<std::uint8_t>(3 * 12);
    std::vector<std::uint8_t>                 indices   = { 0, 0, 0, 1, 0, 2 };
    Words                                     effective, pixelWords;
    NativeCorpusDraw                          draw;
    bool                                      made = false;
    std::string                               makeError;
    NativeGameplayVertexFetchSpan             fetch;
    NativeGameplayDrawView                    view;
    NativeGameplayDrawTarget                  target;
    std::vector<NativeGameplayTextureBinding> bindings;

    explicit Case(PackSpec value = baseSpec())
    : spec(std::move(value))
    {
        commonState(registers);
        registers[0x2200] = 0x24F00732;
        registers[0x2201] = 0x00010706;
        registers[0x2202] = 0x8700000C;
        registers[0x210E] = 0x3F000000;
        registers[0x4800] = 0x2003;
        registers[0x4801] = 0x26;
        for (std::size_t vertex = 0; vertex < 3; ++vertex)
        {
            storeBE32(vertices, vertex * 12, std::bit_cast<std::uint32_t>(float(vertex + 1)));
            storeBE32(vertices, vertex * 12 + 4, std::bit_cast<std::uint32_t>(float(2 * vertex)));
            vertices[vertex * 12 + 8]  = 0x00;
            vertices[vertex * 12 + 9]  = 0x40;
            vertices[vertex * 12 + 10] = 0x80;
            vertices[vertex * 12 + 11] = 0xFF;
        }
        rebuild();
    }

    // The pack and the draw from the case's description.
    void rebuild()
    {
        writeSpecPack(root, spec);
        pack = std::make_unique<NativeCorpusPack>();
        NativeCorpusPackOptions options;
        options.prepareVertex = &gd::PrepareCorpusVertexStage;
        std::string error;
        const bool  loaded = LoadNativeCorpusPack(root, *pack, error, options);
        UNSCOPED_INFO(error);
        REQUIRE(loaded);
        remake();
    }

    // The draw from the current inputs, against the same pack.
    void remake()
    {
        const auto& prepared = pack->PreparedVertexStages()[0];
        live                 = spec.vsCode;
        const auto sites     = std::min<std::size_t>(3, prepared.fetchSlots().size());
        for (std::size_t site = 0; site < sites; ++site)
            for (std::size_t lane = 0; lane < 3; ++lane)
                storeBE32(live, (std::size_t(prepared.fetchSlots()[site]) * 3 + lane) * 4, fetches[site][lane]);
        identity            = {};
        identity.vertexCode = live;
        identity.vertexMetadata.assign(prepared.metadata().begin(), prepared.metadata().end());
        storeBE32(identity.vertexMetadata, 0, 0x2C0);
        for (const auto record : prepared.manifest().fetchRecords)
        {
            identity.fetchRecords.resize(identity.fetchRecords.size() + 4);
            storeBE32(identity.fetchRecords, identity.fetchRecords.size() - 4, record);
        }
        identity.fetchTemplates.assign(prepared.fetchTemplates().begin(), prepared.fetchTemplates().end());
        identity.definitions     = prepared.manifest().definitions;
        identity.definitionsRead = true;

        inputs                  = {};
        inputs.arguments.stride = 12;
        inputs.vertexObject     = 0x50000000;
        inputs.pixelObject      = hasPixel ? 0x50001000 : 0;
        if (hasPixel)
        {
            inputs.pixelCode = spec.psCode;
            inputs.pixelMetadata.assign(32 + pixelInputs.size() * 4, 0);
            storeBE32(inputs.pixelMetadata, 8, psProgram);
            storeBE32(inputs.pixelMetadata, 12, psContext);
            storeBE32(inputs.pixelMetadata, 20, std::uint32_t(pixelInputs.size() << 5 | pixelInputs.size()));
            storeBE32(inputs.pixelMetadata, 24, psInterpolators);
            for (std::size_t input = 0; input < pixelInputs.size(); ++input)
                storeBE32(inputs.pixelMetadata, 32 + input * 4, pixelInputs[input]);
        }
        made = MakeNativeCorpusDraw(*pack, inputs, identity, draw, makeError);
        if (!made)
            return;
        // The guest's words for this draw: the original, the live fetch words,
        // and the exports as linkage left them (retargeted to the PS input
        // register, or replaced by the no-op).
        effective = wordsOf(spec.vsCode);
        for (std::size_t site = 0; site < sites; ++site)
            std::copy(fetches[site].begin(), fetches[site].end(), effective.begin() + prepared.fetchSlots()[site] * 3);
        if (hasPixel)
            for (std::size_t slot = 0; slot < 2; ++slot)
            {
                const auto index = (8 + slot) * 3;
                if (slot < pixelInputs.size())
                    effective[index] = (effective[index] & ~15U) | (pixelInputs[slot] >> 8 & 15U);
                else
                {
                    effective[index]     = 0xC8000000;
                    effective[index + 1] = 0;
                    effective[index + 2] = 0x02000000;
                }
            }
        pixelWords        = hasPixel ? wordsOf(spec.psCode) : Words{};
        registers[0x2180] = draw.program();
        registers[0x2181] = draw.context();
        registers[0x2182] = draw.interpolators();
    }

    void sync()
    {
        view                 = {};
        fetch                = { 0, 0x2000, vertices };
        view.registers       = registers;
        view.vertexMicrocode = effective;
        view.pixelMicrocode  = pixelWords;
        view.vertexFetches   = std::span<const NativeGameplayVertexFetchSpan>(&fetch, 1);
        view.textureBindings = bindings;
        view.indexBytes      = indices;
        view.primitive       = 4;
        view.indexCount      = 3;
        view.indexFormat     = 0;
        view.indexEndian     = 1;
    }

    void depthOnly()
    {
        hasPixel = false;
        rebuild();
        registers[0x2104] = 0;
        registers[0x2208] = 5;
        registers[0x2200] = 0x24F00776;
        registers[0x2201] = 0x00010001;
        registers[0x2202] = 0x87000007;
    }
};

struct Result
{
    bool        built = false;
    std::string error;
};

Result build(Case& c, NativeDrawReplayRecipe& recipe)
{
    REQUIRE(c.made);
    Result result;
    c.sync();
    result.built = BuildNativeCorpusDrawRecipe(c.view, c.draw, c.target, recipe, result.error);
    return result;
}

// Requires the draw to refuse with exactly `reason` in selection and in build.
void refused(const char* name, Case& c, const std::string& reason)
{
    UNSCOPED_INFO(std::string(name) + ": the draw was not made: " + c.makeError);
    REQUIRE(c.made);
    c.sync();
    NativeCorpusSelection  selection;
    std::string            error;
    const bool             selected = SelectNativeCorpusVariants(c.view, c.draw, c.target, selection, error);
    NativeDrawReplayRecipe recipe;
    const auto             built = build(c, recipe);
    if (selected || error != reason || built.built || built.error != reason || !recipe.vertexData.empty() || !recipe.sharedConstants.empty())
    {
        std::cerr << name << ": selection " << (selected ? "accepted" : error) << ", build " << (built.built ? "accepted" : built.error) << '\n';
        UNSCOPED_INFO(name);
        REQUIRE(false);
    }
}

// Requires MakeNativeCorpusDraw to refuse with exactly `reason`.
void notMade(const char* name, const Case& c, const std::string& reason)
{
    if (c.made || c.makeError != reason)
    {
        std::cerr << name << ": " << (c.made ? "made" : c.makeError) << '\n';
        UNSCOPED_INFO(name);
        REQUIRE(false);
    }
}

// Requires MakeNativeCorpusDraw to have made the draw.
void admitted(const char* name, const Case& c)
{
    if (!c.made)
    {
        std::cerr << name << ": " << c.makeError << '\n';
        UNSCOPED_INFO(name);
        REQUIRE(false);
    }
}

void accepted(const char* name, Case& c, NativeCorpusSelection* out = nullptr)
{
    REQUIRE(c.made);
    c.sync();
    NativeCorpusSelection selection;
    std::string           error;
    const bool            selected = SelectNativeCorpusVariants(c.view, c.draw, c.target, selection, error);
    UNSCOPED_INFO(std::string(name) + ": " + error);
    REQUIRE(selected);
    if (out)
        *out = selection;
}

// A stage set where the code has no vertex fetch instruction at all.
PackSpec noFetchSpec()
{
    auto spec = baseSpec();
    // Slots 3, 6 and 7 become ALU instructions and no record names them.
    setPair(spec.vsCode, 0, execClause(3, 1, 0), execClause(4, 2, 0));
    setPair(spec.vsCode, 1, execClause(6, 2, 0), execClause(8, 3, 0));
    spec.mutateManifest = [](gd::CorpusVertexStage& manifest)
    {
        manifest.header[7] = 0;
        manifest.fetchRecords.clear();
    };
    spec.vsRequirements = "[requirements]\nuses_loops = false\ntextures = []\nzero_descriptor_bias_slots = []\nvertex_texture_fetch = false\nfetch_destination_registers = []\n"
                          "fetch_sites = []\nexport_sites = [{ slot = 8, original_destination = 5 }, { slot = 9, original_destination = 6 }]\n";
    return spec;
}

} // namespace

TEST_CASE("native_corpus_draw", "[ctest][native-corpus-draw]")
{
    {
        Case                   c;
        NativeDrawReplayRecipe recipe;
        UNSCOPED_INFO(c.makeError);
        REQUIRE(c.made);
        const auto result = build(c, recipe);
        UNSCOPED_INFO(result.error);
        REQUIRE(result.built);
        const auto& vertex = c.pack->stages()[0];
        const auto& pixel  = c.pack->stages()[1];
        UNSCOPED_INFO("a corpus draw binds the whole control ABI and the selected variants' artifacts");
        REQUIRE((recipe.sharedConstants.size() == kNativeCorpusSharedConstantBytes && recipe.vertexAttributeCount == 3 && recipe.vertexStrideBytes == 48 &&
                 recipe.sharedVertexShaderDxil == vertex.variants[0].dxil && recipe.sharedPixelShaderDxil == pixel.variants[0].dxil && !recipe.shaderVersion &&
                 recipe.vertexShaderHash == NativeCorpusStageHash(vertex) && recipe.pixelShaderHash == NativeCorpusStageHash(pixel) && recipe.vertexShaderHash != 0 &&
                 recipe.pixelShaderHash != recipe.vertexShaderHash));
        // c31: alpha function greater, enabled, the target's coverage, no parameter.
        // c32.x: no color scale outside k_2_10_10_10_FLOAT.
        UNSCOPED_INFO("pixel controls carry the alpha test, coverage and output scale");
        REQUIRE((word(recipe.sharedConstants, 496) == 4 && word(recipe.sharedConstants, 500) == 1 && word(recipe.sharedConstants, 504) == c.target.sampleMask &&
                 word(recipe.sharedConstants, 508) == 0 && word(recipe.sharedConstants, 512) == std::bit_cast<std::uint32_t>(1.0F) &&
                 word(recipe.sharedConstants, 300) == 0x3F000000));
        // Site 0 is r1 with swizzle xyzw. Site 1 is predicated on p0 and writes r2
        // as zero, one, z, keep. Site 2 is the mini fetch into r3.
        UNSCOPED_INFO("fetch controls carry destination, predicate, swizzle and the site's own attribute");
        REQUIRE((word(recipe.sharedConstants, 528) == 1 && word(recipe.sharedConstants, 532) == (0U | 1U << 3 | 2U << 6 | 3U << 9) &&
                 word(recipe.sharedConstants, 536) == 0 && word(recipe.sharedConstants, 544) == (2U | 0x100U | 0x200U) &&
                 word(recipe.sharedConstants, 548) == (4U | 5U << 3 | 2U << 6 | 7U << 9) && word(recipe.sharedConstants, 552) == 1 &&
                 word(recipe.sharedConstants, 560) == 3 && word(recipe.sharedConstants, 568) == 2));
        UNSCOPED_INFO("the controls come from the resolver's decode, mini fetch included");
        REQUIRE((c.draw.fetches().size() == 3 && !c.draw.fetches()[0].mini && c.draw.fetches()[1].predicated && c.draw.fetches()[2].mini && c.draw.fetches()[2].slot == 7 &&
                 c.draw.attributes().size() == 3 && c.draw.attributes()[2].fetchConstant == 0 && c.draw.attributes()[2].strideBytes == 12));
        // Export 0 runs into the pixel input's register (0); export 1 is the no-op.
        UNSCOPED_INFO("export controls enable the retargeted export and skip the no-op instruction");
        REQUIRE((word(recipe.sharedConstants, 784) == (1U | 0U << 8) && word(recipe.sharedConstants, 788) == 0));
        UNSCOPED_INFO("no control reaches beyond the listed sites");
        for (std::size_t offset = 576; offset < 784; offset += 4)
            REQUIRE(word(recipe.sharedConstants, offset) == 0);
        for (std::size_t offset = 792; offset < 912; offset += 4)
            REQUIRE(word(recipe.sharedConstants, offset) == 0);
        UNSCOPED_INFO("the loop constants keep bytes 336..463 and the clip plane stays clear");
        REQUIRE(word(recipe.sharedConstants, 464) == 0);

        // Layout equivalence: the draw-owned layout decodes exactly what a
        // catalog interface with the same attributes does.
        NativeGameplayShaderInterface catalog;
        catalog.vertexShaderHash      = 1;
        catalog.pixelShaderHash       = 2;
        catalog.vertexShaderDxil      = { 'D', 'X', 'B', 'C' };
        catalog.pixelShaderDxil       = { 'P', 'S', 'D', 'X' };
        catalog.vertexGuestWordDigest = wordDigest(c.effective);
        catalog.pixelGuestWordDigest  = wordDigest(c.pixelWords);
        catalog.vertexDxilDigest      = rex::crypto::sha256(std::string_view("DXBC"));
        catalog.pixelDxilDigest       = rex::crypto::sha256(std::string_view("PSDX"));
        catalog.vertexAttributes.assign(c.draw.attributes().begin(), c.draw.attributes().end());
        catalog.rasterizedDepth     = true;
        catalog.independentSamplers = true;
        catalog.alphaTestEnabled    = true;
        catalog.alphaTestCompare    = 4;
        catalog.shaderProgram       = c.draw.program();
        catalog.shaderContext       = c.draw.context();
        catalog.shaderInterpolators = c.draw.interpolators();
        NativeDrawReplayRecipe classic;
        std::string            error;
        UNSCOPED_INFO(error);
        REQUIRE(BuildNativeGameplayDrawRecipe(c.view, catalog, classic, error));
        UNSCOPED_INFO("the corpus recipe's vertices, indices and state equal the catalog recipe's");
        REQUIRE((recipe.vertexData == classic.vertexData && recipe.indices == classic.indices && recipe.depth.compare == classic.depth.compare &&
                 recipe.viewport.width == classic.viewport.width && recipe.vertexConstants == classic.vertexConstants && recipe.pixelConstants == classic.pixelConstants &&
                 std::equal(classic.sharedConstants.begin(), classic.sharedConstants.begin() + 336, recipe.sharedConstants.begin())));
        std::shared_ptr<const NativeDrawReplayAdmission> admission;
        UNSCOPED_INFO(error);
        auto admitted = recipe;
        REQUIRE((AdmitNativeDrawReplayRecipe(std::move(admitted), admission, error) && admission));

        // A pixel stage that declares both exports keeps the second one, into
        // the register its input names.
        auto twoInputs           = baseSpec();
        twoInputs.psRequirements = replaceText(twoInputs.psRequirements, "inputs = [0]", "inputs = [0, 1]");
        Case both(twoInputs);
        both.pixelInputs = { 0x050, 0x1B0 };
        both.remake();
        UNSCOPED_INFO(both.makeError);
        REQUIRE(both.made);
        REQUIRE(build(both, recipe).built);
        REQUIRE((word(recipe.sharedConstants, 784) == (1U | 0U << 8) && word(recipe.sharedConstants, 788) == (1U | 1U << 8)));
    }

    {
        // The draw is made from the pack and the draw's own inputs.
        Case c;
        c.inputs.pixelCode[0] ^= 1;
        c.made = MakeNativeCorpusDraw(*c.pack, c.inputs, c.identity, c.draw, c.makeError);
        notMade("pixel words no stage carries", c, "corpus_pixel_unknown");
        auto twin      = baseSpec();
        twin.twinPixel = true;
        notMade("pixel words two stages carry", Case(twin), "corpus_pixel_ambiguous");

        c = Case();
        c.live[4 * 12] ^= 1;
        c.identity.vertexCode = c.live;
        c.made                = MakeNativeCorpusDraw(*c.pack, c.inputs, c.identity, c.draw, c.makeError);
        notMade("code changed outside the patch sites", c, "mutation_outside_patch_site");
        c.identity.vertexCode = {};
        c.made                = MakeNativeCorpusDraw(*c.pack, c.inputs, c.identity, c.draw, c.makeError);
        notMade("no vertex words", c, "vertex_code_size");

        auto moved           = baseSpec();
        moved.vsRequirements = replaceText(moved.vsRequirements, "slot = 6, destination_register = 2", "slot = 5, destination_register = 2");
        notMade("a fetch at a slot the stage does not list", Case(moved), "corpus_fetch_interface");

        c            = Case();
        c.fetches[2] = fetchWords(5, kXyzw, 6, kMini, 0, 2);
        c.remake();
        notMade("a destination the stage's switch does not write", c, "corpus_fetch_destination");
        c            = Case();
        c.fetches[2] = fetchWords(3, 4U | 6U << 3, 6, kMini, 0, 2);
        c.remake();
        notMade("the reserved swizzle component", c, "fetch_destination_swizzle_reserved");

        // A stale word may name another source than the original does.
        c = Case();
        c.fetches[0][0] |= 1U << 11;
        c.remake();
        notMade("a fetch with relative source addressing", c, "corpus_fetch_source");
        c = Case();
        c.fetches[0][0] |= 3U << 5;
        c.remake();
        notMade("a fetch reading another source register", c, "corpus_fetch_source");
        c = Case();
        c.fetches[1][0] |= 1U << 30;
        c.remake();
        notMade("a fetch with another source swizzle", c, "corpus_fetch_source");

        // A mini fetch keeps the layout of the full fetch that ran. The full
        // fetch before it is predicated, so it may not have.
        c            = Case();
        c.fetches[0] = fetchWords(1, kXyzw, 37, kNotNormalized, 4, 0);
        c.remake();
        notMade("a mini fetch after a predicated full fetch with another stride before it", c, "corpus_mini_fetch_inheritance");
        c            = Case();
        c.fetches[1] = fetchWords(2, kXyzw, 6, 0, 3, 2);
        c.fetches[0] = fetchWords(1, kXyzw, 37, kNotNormalized, 4, 0);
        c.remake();
        UNSCOPED_INFO("an unpredicated full fetch before the mini fetch settles its layout: " + c.makeError);
        REQUIRE(c.made);
        c            = Case();
        c.fetches[0] = fetchWords(1, kXyzw, 37, kNotNormalized | kPredicated, 3, 0);
        c.remake();
        notMade("a mini fetch whose every full fetch before it is predicated", c, "corpus_mini_fetch_inheritance");
        c            = Case();
        c.fetches[2] = fetchWords(3, kXyzw, 6, kMini, 0, 2);
        c.fetches[1] = fetchWords(2, kXyzw, 6, kPredicated, 3, 2, true);
        c.remake();
        UNSCOPED_INFO("equal layouts agree whichever predicated fetch ran: " + c.makeError);
        REQUIRE(c.made);

        // A full fetch addresses by the vertex index, which the hardware puts in
        // r0.x: anything that may write r0 before a full fetch refuses it.
        auto writer = baseSpec();
        setSlot(writer.vsCode, 4, { 0x000F0000, 0, 0 });
        notMade("an ALU write to r0 before a full fetch", Case(writer), "corpus_fetch_source");
        writer = baseSpec();
        setSlot(writer.vsCode, 10, { 0x000F0000, 0, 0 });
        {
            Case after(writer);
            UNSCOPED_INFO("a write to r0 after every fetch leaves the index alone: " + after.makeError);
            REQUIRE(after.made);
        }
        writer = baseSpec();
        setSlot(writer.vsCode, 4, { 0x00F00000, 0, 0 });
        notMade("a scalar write to r0 before a full fetch", Case(writer), "corpus_fetch_source");
        writer = baseSpec();
        setSlot(writer.vsCode, 4, { 0x000F0000 | 1U << 6, 0, 0 });
        notMade("a relative write before a full fetch", Case(writer), "corpus_fetch_source");

        // Conditional control flow can skip any fetch, so the unpredicated full
        // fetch no longer settles which layout a mini fetch inherits.
        auto       strides     = baseSpec();
        const auto conditional = (execClause(4, 2, 0) & ~(std::uint64_t(15) << 44)) | std::uint64_t(3) << 44;
        c                      = Case(strides);
        c.fetches[1]           = fetchWords(2, kXyzw, 6, 0, 4, 2);
        c.remake();
        UNSCOPED_INFO("straight control flow: an unpredicated full fetch settles the layout: " + c.makeError);
        REQUIRE(c.made);
        setPair(strides.vsCode, 0, execClause(3, 1, 1), conditional);
        c            = Case(strides);
        c.fetches[1] = fetchWords(2, kXyzw, 6, 0, 4, 2);
        c.remake();
        notMade("a fetch clause after a conditional clause", c, "corpus_control_flow");

        // The translation numbers its fetch sites in its own order; clauses that
        // run them out of numeric order are matched by slot, and each control
        // names the decoded attribute of its fetch.
        auto reordered = baseSpec();
        setPair(reordered.vsCode, 0, execClause(6, 1, 1), execClause(3, 1, 1));
        setPair(reordered.vsCode, 1, execClause(7, 1, 1), execClause(4, 2, 0));
        setPair(reordered.vsCode, 2, execClause(8, 3, 0), 0);
        c = Case(reordered);
        UNSCOPED_INFO("fetch clauses out of numeric order: " + c.makeError);
        REQUIRE(c.made);
        const auto& controls = c.draw.fetches();
        UNSCOPED_INFO("the controls follow the sites, each naming its decoded attribute");
        REQUIRE((controls.size() == 3 && controls[0].slot == 3 && controls[0].attribute == 1 && controls[1].slot == 6 && controls[1].attribute == 0 && controls[2].slot == 7 &&
                 controls[2].attribute == 2));

        // A full fetch addresses by r0.x, and the translation starts r0.x as the
        // vertex index, so a read of it is admitted however it is consumed.
        // Fetches first, then the ALU clause, then the exports; the ALU words
        // are the instruction under test at slot 4 and its reader at slot 5.
        const auto fetchesFirst = [](PackSpec& spec)
        {
            setPair(spec.vsCode, 0, execClause(3, 1, 1), execClause(6, 2, 5));
            setPair(spec.vsCode, 1, execClause(4, 2, 0), execClause(8, 3, 0));
        };
        const auto conditionalAlu = [](PackSpec& spec)
        {
            setPair(spec.vsCode, 1, (execClause(4, 2, 0) & ~(std::uint64_t(15) << 44)) | std::uint64_t(3) << 44, execClause(8, 3, 0));
        };
        // An ADDv writing r17 from src1 = r0 (select bit 31): swizzle 0 is xyzw. Scalar
        // opcode 50 is retain_prev, which takes no operand.
        constexpr std::array<std::uint32_t, 3> kReaderX{ 0xC80F0011, 0, 0x80000000U };
        // MULv (opcode 1) takes two operands, MADv (opcode 11) three; the third
        // operand is r0 in both, with the select bit 29.
        constexpr std::uint32_t kThirdIsR0 = 1U << 29;
        const auto              readerOf   = [&](std::uint32_t vectorOpcode, std::uint32_t swizzle3)
        {
            return std::array<std::uint32_t, 3>{ 0xC80F0011, swizzle3, kThirdIsR0 | vectorOpcode << 24 };
        };
        // Slot 4 holds `words`, slot 5 the x reader, behind the fetches.
        const auto readerAfter = [&](const std::array<std::uint32_t, 3>& words)
        {
            auto spec = baseSpec();
            fetchesFirst(spec);
            setSlot(spec.vsCode, 4, words);
            setSlot(spec.vsCode, 5, kReaderX);
            return spec;
        };
        // A fetch of `slot` writing r0 with the swizzle (the stage lists it).
        const auto fetchIntoR0 = [&](Case& target, std::size_t site, std::uint32_t swizzle, bool predicated)
        {
            auto& words = target.fetches[site];
            words[0]    = (words[0] & ~(63U << 12)) | 0U << 12;
            words[1]    = (words[1] & ~0xFFFU & ~kPredicated) | swizzle | (predicated ? kPredicated : 0U);
            target.remake();
        };
        const auto listsR0 = [](PackSpec spec, unsigned slot, unsigned was, const char* registers)
        {
            spec.vsRequirements = replaceText(spec.vsRequirements, "slot = " + std::to_string(slot) + ", destination_register = " + std::to_string(was), "slot = " + std::to_string(slot) + ", destination_register = 0");
            spec.vsRequirements = replaceText(spec.vsRequirements, "fetch_destination_registers = [1, 2, 3]", std::string("fetch_destination_registers = ") + registers);
            return spec;
        };
        constexpr std::uint32_t kKeepXyzw = 7U | 1U << 3 | 2U << 6 | 3U << 9;

        auto reads = baseSpec();
        fetchesFirst(reads);
        setSlot(reads.vsCode, 4, kReaderX);
        admitted("a Grass-shaped ALU read of the incoming r0.x", Case(reads));

        // A NormalMap-shaped stage: y and z are written first, then a 2D texture
        // fetch (opcode 1) at slot 10 sources r0.zyz. It does not consume the x
        // that holds the index, and a fetch source is no longer a read to refuse.
        auto normalMap = baseSpec();
        setSlot(normalMap.vsCode, 4, { 0x00060000, 0, 0 });
        setPair(normalMap.vsCode, 1, execClause(6, 2, 5), execClause(8, 3, 16));
        setSlot(normalMap.vsCode, 10, { 0x00005001, 0x000006A8, 0 });
        admitted("a texture fetch on r0.zyz after y and z are defined", Case(normalMap));

        // Operands the opcode does and does not consume may name r0.
        reads = baseSpec();
        fetchesFirst(reads);
        setSlot(reads.vsCode, 4, readerOf(1, 0));
        {
            Case unused(reads);
            UNSCOPED_INFO("MULv does not read its third operand: " + unused.makeError);
            REQUIRE(unused.made);
        }
        setSlot(reads.vsCode, 4, readerOf(11, 0));
        admitted("MADv reading its third operand r0.x", Case(reads));
        // Swizzle 0xB1 selects y in all four lanes (swizzles are lane-relative).
        setSlot(reads.vsCode, 4, readerOf(11, 0xB1));
        {
            Case lanes(reads);
            UNSCOPED_INFO("a third operand that selects only y: " + lanes.makeError);
            REQUIRE(lanes.made);
        }

        // A scalar operand's lanes (`a` = W, `b` = X) are already source components:
        // the swizzle applies once, not again to the lane it chose. The vector half
        // here writes r0.x, so the scalar half's read still sees the old value.
        // SEQs reads `a` only; ADDs reads `a` and `b`; MULSc reads r0 at `b`.
        const auto scalarAfter = [&](std::uint32_t word0, std::uint32_t swizzle, std::uint32_t word2 = kThirdIsR0)
        {
            return readerAfter({ word0, swizzle, word2 });
        };
        constexpr std::uint32_t kSeqs = 0x1C110100, kAdds = 0x00110100, kMulsc = 0xA8110100;
        admitted("a scalar operand whose a lane selects x", Case(scalarAfter(kSeqs, 0x41)));
        admitted("a two-component scalar operand whose b lane selects x", Case(scalarAfter(kAdds, 0x00)));
        admitted("a scalar-constant operation reading r0 at x", Case(scalarAfter(kMulsc, 0x00, 0)));
        for (const auto& [name, word0, swizzle, word2] : { std::tuple{ "a scalar operand whose a lane selects another component", kSeqs, 0x00U, kThirdIsR0 },
                                                           std::tuple{ "a two-component scalar operand selecting neither lane x", kAdds, 0x01U, kThirdIsR0 },
                                                           std::tuple{ "a scalar-constant operation reading r0 at y", kMulsc, 0x01U, 0U } })
        {
            Case scalar(scalarAfter(word0, swizzle, word2));
            UNSCOPED_INFO(std::string(name) + ": " + scalar.makeError);
            REQUIRE(scalar.made);
        }

        // Whatever wrote r0 before a read does not matter: the shader runs every
        // instruction on the translated start value.
        {
            Case written(readerAfter({ 0x000F0000, 0, 0 }));
            UNSCOPED_INFO("a read after a complete unpredicated write of r0: " + written.makeError);
            REQUIRE(written.made);
        }
        {
            Case xOnly(readerAfter({ 0x00010000, 0, 0 }));
            UNSCOPED_INFO("a write of x alone defines x: " + xOnly.makeError);
            REQUIRE(xOnly.made);
        }
        for (const auto& [name, words] : { std::pair{ "a read after a write of yzw only", std::array<std::uint32_t, 3>{ 0x000E0000, 0, 0 } },
                                           std::pair{ "a read after a predicated write of r0", std::array<std::uint32_t, 3>{ 0x000F0000, 1U << 28, 0 } },
                                           std::pair{ "a read after a relative write", std::array<std::uint32_t, 3>{ 0x000F0000 | 1U << 6, 0, 0 } },
                                           std::pair{ "a read after an export", std::array<std::uint32_t, 3>{ 0x000F8000, 0, 0 } } })
            admitted(name, Case(readerAfter(words)));

        // A vertex fetch into r0 before an ALU read (a Terrain-style position
        // fetch into r0, then ALU on r0).
        {
            auto spec = listsR0(readerAfter({ 0x000F0011, 0, 0 }), 6, 2, "[0, 1, 3]");
            Case terrain(spec);
            fetchIntoR0(terrain, 1, kXyzw, false);
            UNSCOPED_INFO("a read after an unpredicated vfetch into r0.xyzw: " + terrain.makeError);
            REQUIRE(terrain.made);
            fetchIntoR0(terrain, 1, kKeepXyzw, false);
            admitted("a read after a vfetch into r0 that keeps x", terrain);
            fetchIntoR0(terrain, 1, kXyzw, true);
            admitted("a read after a predicated vfetch into r0", terrain);
        }
        // A fetch into r0 that keeps x leaves the index for a later full fetch;
        // one that writes x does not.
        {
            auto spec = listsR0(baseSpec(), 3, 1, "[0, 2, 3]");
            Case keeps(spec);
            fetchIntoR0(keeps, 0, kKeepXyzw, false);
            UNSCOPED_INFO("a full fetch after a vfetch into r0.yzw: " + keeps.makeError);
            REQUIRE(keeps.made);
            fetchIntoR0(keeps, 0, kXyzw, false);
            notMade("a full fetch after a vfetch into r0.x", keeps, "corpus_fetch_source");
        }

        // Clauses after the first conditional are not followed: no fetch in them.
        reads = baseSpec();
        fetchesFirst(reads);
        conditionalAlu(reads);
        {
            Case conditionalOnly(reads);
            UNSCOPED_INFO("a conditional ALU clause after every fetch: " + conditionalOnly.makeError);
            REQUIRE(conditionalOnly.made);
        }
        setSlot(reads.vsCode, 5, kReaderX);
        admitted("an ALU read of r0.x in a conditional clause", Case(reads));
        {
            auto spec = listsR0(reads, 6, 2, "[0, 1, 3]");
            Case defined(spec);
            fetchIntoR0(defined, 1, kXyzw, false);
            UNSCOPED_INFO("a conditional read of r0.x the prefix defined: " + defined.makeError);
            REQUIRE(defined.made);
        }
        setSlot(reads.vsCode, 4, { 0x000F0000, 0, 0 });
        admitted("a conditional write before a conditional read", Case(reads));
        {
            auto spec = baseSpec();
            setPair(spec.vsCode, 0, execClause(3, 1, 1), (execClause(6, 2, 5) & ~(std::uint64_t(15) << 44)) | std::uint64_t(3) << 44);
            notMade("a fetch clause that is conditional", Case(spec), "corpus_control_flow");
        }
        // Control flow that could run the prefix again, or cannot be followed.
        const auto flowAfterFetches = [&](std::uint64_t flow)
        {
            auto spec = baseSpec();
            setPair(spec.vsCode, 0, execClause(3, 1, 1), execClause(6, 2, 5));
            setPair(spec.vsCode, 1, flow, execClause(4, 2, 0));
            setPair(spec.vsCode, 2, execClause(8, 3, 0), 0);
            return spec;
        };
        constexpr auto kCondJmp = std::uint64_t(11) << 44, kCondCall = std::uint64_t(9) << 44;
        {
            Case forward(flowAfterFetches(kCondJmp | 4));
            UNSCOPED_INFO("a jump past the prefix: " + forward.makeError);
            REQUIRE(forward.made);
        }
        notMade("a jump into the prefix", Case(flowAfterFetches(kCondJmp | 0)), "corpus_control_flow");
        notMade("a call", Case(flowAfterFetches(kCondCall | 4)), "corpus_control_flow");

        // A full fetch slot that runs again after r0 was written fetches by the
        // new r0: fetches, a write of r0, then slot 3 once more.
        auto again = baseSpec();
        setPair(again.vsCode, 0, execClause(3, 1, 1), execClause(6, 2, 5));
        setPair(again.vsCode, 1, execClause(4, 2, 0), execClause(3, 1, 1));
        setPair(again.vsCode, 2, execClause(8, 3, 0), 0);
        {
            Case before(again);
            UNSCOPED_INFO("the repeated full fetch with r0 untouched: " + before.makeError);
            REQUIRE(before.made);
        }
        setSlot(again.vsCode, 4, { 0x000F0000, 0, 0 });
        notMade("a full fetch slot that runs again after r0 was written", Case(again), "corpus_fetch_source");

        // full A, mini M, full B, mini M: M inherits A and then B.
        auto twice = baseSpec();
        setPair(twice.vsCode, 0, execClause(3, 1, 1), execClause(7, 1, 1));
        setPair(twice.vsCode, 1, execClause(6, 1, 1), execClause(7, 1, 1));
        setPair(twice.vsCode, 2, execClause(8, 3, 0), 0);
        c            = Case(twice);
        c.fetches[1] = fetchWords(2, kXyzw, 6, 0, 3, 2);
        c.remake();
        UNSCOPED_INFO("both executions of the mini fetch inherit equal layouts: " + c.makeError);
        REQUIRE(c.made);
        c            = Case(twice);
        c.fetches[1] = fetchWords(2, kXyzw, 6, 0, 4, 2);
        c.remake();
        notMade("a mini fetch run twice that inherits different strides", c, "corpus_mini_fetch_inheritance");

        // The live pixel metadata must describe the interface the selected stage
        // was translated for.
        c             = Case();
        c.pixelInputs = { 0x150 };
        c.remake();
        notMade("a pixel input register the stage was not translated for", c, "corpus_pixel_interface");
        c.pixelInputs = { 0x050, 0x1B0 };
        c.remake();
        notMade("a pixel input the stage was not translated for", c, "corpus_pixel_interface");
        // Two inputs that name one register are the translator's single input.
        c             = Case();
        c.pixelInputs = { 0x050, 0x0B0 };
        c.remake();
        UNSCOPED_INFO("pixel inputs sharing a register: " + c.makeError);
        REQUIRE(c.made);

        notMade("a vertex stage with no fetch", Case(noFetchSpec()), "corpus_no_vertex_fetches");
        std::cout << "Corpus draw: the draw is made from the pack and its own inputs; pixel ambiguity, mutation, fetch interface, source and mini inheritance refuse\n";
    }

    {
        // The translation starts r0.x as the host vertex index, so the recipe's
        // indices must be the SDK's: the offset added, masked to 24 bits and clamped
        // to the register range. Eight vertices cover the offset indices.
        const auto widened = [](Case& c)
        {
            c.vertices.assign(8 * 12, 0);
            c.registers[0x4801] = 0x62;
        };
        const auto indicesOf = [](const NativeDrawReplayRecipe& recipe)
        {
            return std::vector<std::uint32_t>(recipe.indexSpan().begin(), recipe.indexSpan().end());
        };
        Case c;
        widened(c);
        c.registers[0x2102] = 5;
        NativeDrawReplayRecipe recipe;
        auto                   result = build(c, recipe);
        UNSCOPED_INFO("an index offset of 5: " + result.error);
        REQUIRE(result.built);
        REQUIRE(indicesOf(recipe) == std::vector<std::uint32_t>{ 5, 6, 7 });
        c.registers[0x2101] = 6;
        c.registers[0x2100] = 6;
        result              = build(c, recipe);
        UNSCOPED_INFO("a clamp range of one index: " + result.error);
        REQUIRE(result.built);
        REQUIRE(indicesOf(recipe) == std::vector<std::uint32_t>{ 6, 6, 6 });

        // The steps the shader does not repeat refuse rather than differ.
        const auto draws = [&](const char* name, const std::function<void(Case&)>& change, const std::string& reason)
        {
            Case d;
            widened(d);
            d.sync();
            change(d);
            NativeDrawReplayRecipe out;
            std::string            error;
            const bool             built = BuildNativeCorpusDrawRecipe(d.view, d.draw, d.target, out, error);
            UNSCOPED_INFO(std::string(name) + ": " + (built ? "built" : error));
            REQUIRE((!built && error == reason));
        };
        draws("a line loop, whose closing vertex the SDK zeroes", [](Case& d)
              {
                  d.view.primitive = 12;
              },
              "unsupported gameplay primitive topology");
        draws("an index endian the host does not swap", [](Case& d)
              {
                  d.view.indexEndian = 3;
              },
              "gameplay draw has an unsupported or incomplete indexed stream");
        draws("an empty index range", [](Case& d)
              {
                  d.registers[0x2101] = 5;
                  d.registers[0x2100] = 4;
                  d.view.registers    = d.registers;
              },
              "gameplay vertex index bounds are malformed");
        draws("upper register bits the SDK ignores", [](Case& d)
              {
                  d.registers[0x2102] = 0x01000005;
                  d.view.registers    = d.registers;
              },
              "gameplay vertex index bounds are malformed");
        std::cout << "Corpus draw: the recipe's indices carry the index offset and clamp that r0.x starts from; line loops, other index endians and malformed ranges refuse\n";
    }

    {
        // Program, context and interpolators are the metadata's fold.
        Case c;
        c.registers[0x2180] ^= 1;
        refused("a program word the metadata does not fold to", c, "corpus_program_mismatch");
        c.registers[0x2180] = c.draw.program();
        c.registers[0x2181] ^= 1U << 20;
        refused("a context word the metadata does not fold to", c, "corpus_context_mismatch");
        c.registers[0x2181] = c.draw.context();
        c.registers[0x2182] ^= 1;
        refused("interpolator state the metadata does not fold to", c, "corpus_interpolator_mismatch");
        c.registers[0x2182] = c.draw.interpolators();
        accepted("the folded words", c);
        UNSCOPED_INFO("the export count in the program word is the pixel stage's, not the vertex stage's");
        REQUIRE(((c.draw.program() >> 20 & 15U) == 0 && c.draw.context() == 4));

        auto twoInputs           = baseSpec();
        twoInputs.psRequirements = replaceText(twoInputs.psRequirements, "inputs = [0]", "inputs = [0, 1]");
        Case two(twoInputs);
        two.pixelInputs = { 0x050, 0x1B0 };
        two.remake();
        REQUIRE(two.made);
        UNSCOPED_INFO("a second pixel input raises the program's export count");
        REQUIRE(((two.draw.program() >> 20 & 15U) == 1 && two.draw.program() != c.draw.program()));

        c.psProgram = 1U << 31;
        c.remake();
        refused("vertex index generation", c, "vertex_index_generation_unsupported");
        c.psProgram = 1U << 24;
        c.remake();
        {
            // The shared state check refuses the export mode too.
            NativeDrawReplayRecipe recipe;
            refused("a vertex export mode other than position-only", c, "vertex_export_mode_unsupported");
            UNSCOPED_INFO("the shared state check agrees");
            REQUIRE((!build(c, recipe).built && build(c, recipe).error == "vertex_export_mode_unsupported"));
        }
        c.psProgram = 1U << 18;
        c.psContext = 4 | 3U << 8;
        c.remake();
        NativeCorpusSelection selection;
        accepted("a generated parameter at interpolator 3", c, &selection);
        NativeDrawReplayRecipe recipe;
        REQUIRE(build(c, recipe).built);
        UNSCOPED_INFO("the generated pixel parameter is the interpolator register plus one");
        REQUIRE((selection.generatedPixelParameter == 4 && word(recipe.sharedConstants, 508) == 4));
        c.psContext = 4 | 16U << 8;
        c.remake();
        refused("a generated parameter beyond the interpolators", c, "generated_pixel_parameter_register");
        c.psProgram = 0;

        // Sample control: 0 every declared input centroid, 1 none, 2 by pattern, 3 reserved.
        c.psContext = 0;
        c.remake();
        accepted("centroid control 0", c, &selection);
        UNSCOPED_INFO("control 0 makes every declared input centroid and picks that variant");
        REQUIRE((selection.centroidInputs == std::vector<std::uint32_t>{ 0 } && selection.pixelVariant == &c.pack->stages()[1].variants[1]));
        c.psContext = 4;
        c.remake();
        accepted("centroid control 1", c, &selection);
        REQUIRE((selection.centroidInputs.empty() && selection.pixelVariant == &c.pack->stages()[1].variants[0]));
        c.psContext = 8;
        c.remake();
        accepted("centroid control 2 with a clear pattern bit", c, &selection);
        UNSCOPED_INFO("control 2 takes the inputs whose pattern bit is clear");
        REQUIRE(selection.centroidInputs == std::vector<std::uint32_t>{ 0 });
        c.psInterpolators = 1U << 16;
        c.remake();
        accepted("centroid control 2 with a set pattern bit", c, &selection);
        REQUIRE(selection.centroidInputs.empty());
        c.psInterpolators = 0xFFFE0000U;
        c.remake();
        accepted("the pattern bit of an undeclared input is ignored", c, &selection);
        REQUIRE(selection.centroidInputs == std::vector<std::uint32_t>{ 0 });
        c.psInterpolators = 0;
        c.psContext       = 12;
        c.remake();
        refused("the reserved sample control", c, "interpolator_sample_control_reserved");

        // A single-sample draw samples the center, as a centroid input does.
        c.psContext = 0;
        c.remake();
        c.target.sampleCount = 1;
        accepted("a single-sample target", c, &selection);
        UNSCOPED_INFO("a single-sample draw takes the variant with no centroid inputs");
        REQUIRE((selection.centroidInputs.empty() && selection.pixelVariant == &c.pack->stages()[1].variants[0]));
        auto centroidOnly       = baseSpec();
        centroidOnly.psVariants = { { textBytes("PSCC"), { 0 } } };
        Case only(centroidOnly);
        only.psContext = 0;
        only.remake();
        only.target.sampleCount = 1;
        accepted("a single-sample draw with only the centroid variant", only, &selection);
        UNSCOPED_INFO("the centroid variant computes the center's values at one sample");
        REQUIRE((selection.centroidInputs == std::vector<std::uint32_t>{ 0 } && selection.pixelVariant == &only.pack->stages()[1].variants[0]));
        only.target.sampleCount = 4;
        accepted("the same variant for a multisampled draw", only, &selection);
        only.psContext = 4;
        only.remake();
        only.target.sampleCount = 1;
        accepted("a single-sample draw with no input centroid and only the centroid variant", only, &selection);
        UNSCOPED_INFO("every single-sample control samples the center, so the centroid variant stands in for the empty set");
        REQUIRE((selection.centroidInputs == std::vector<std::uint32_t>{ 0 } && selection.pixelVariant == &only.pack->stages()[1].variants[0]));
        only.target.sampleCount = 4;
        refused("a multisampled draw with no input centroid and only the centroid variant", only, "centroid_variant_missing");
        c.target.sampleCount = 4;
        c.psContext          = 0;
        c.remake();
        c.spec.psVariants = { { textBytes("PSXX"), {} } };
        c.rebuild();
        refused("a required centroid set with no compiled variant", c, "centroid_variant_missing");
        c.psContext = 4;
        c.remake();
        accepted("the variant of the empty set remains", c);
        std::cout << "Corpus draw: program words are the metadata's fold; sample control selects the recorded centroid variant, single-sample draws accept either; reserved values refuse\n";
    }

    {
        // Alpha, outputs and color target.
        Case c;
        for (const std::uint32_t control : { 0x8700000DU, 0x8700000FU, 0x87000009U, 0x8700000AU })
        {
            c.registers[0x2202] = control;
            refused("an alpha comparison outside greater and greater-equal", c, "alpha_function_unsupported");
        }
        c.registers[0x2202] = 0x8700000E;
        NativeDrawReplayRecipe recipe;
        UNSCOPED_INFO("greater-equal is implemented");
        REQUIRE(build(c, recipe).built);
        REQUIRE((word(recipe.sharedConstants, 496) == 6 && word(recipe.sharedConstants, 500) == 1));
        c.registers[0x2202] = 0x87000000;
        UNSCOPED_INFO("a disabled alpha test builds with its enable clear");
        REQUIRE(build(c, recipe).built);
        REQUIRE((word(recipe.sharedConstants, 496) == 0 && word(recipe.sharedConstants, 500) == 0));
        c.registers[0x2202]     = 0x8700000C;
        const auto requirements = c.spec.psRequirements;
        c.spec.psRequirements   = replaceText(requirements, "alpha_test_applicable = true", "alpha_test_applicable = false");
        c.rebuild();
        refused("an alpha test on a pixel shader without color 0", c, "alpha_test_unapplicable");
        c.spec.psRequirements = replaceText(requirements, "depth = false", "depth = true");
        c.rebuild();
        refused("a pixel shader that exports depth", c, "pixel_depth_export_unsupported");
        c.spec.psRequirements = replaceText(requirements, "color_targets = [0]", "color_targets = []");
        c.rebuild();
        refused("a pixel shader that exports no color", c, "corpus_pixel_outputs");
        c.spec.psRequirements = replaceText(requirements, "color_targets = [0]", "color_targets = [0, 1]");
        c.rebuild();
        c.target.colorTargetCount = 2;
        c.registers[0x2003]       = 5U << 16;
        refused("a second target of an unsupported format", c, "second_target_format_unsupported");
        c.registers[0x2003] = 2U << 16;
        accepted("a second target in k_2_10_10_10", c);
        // The bound form decides the targets: the stage's exports only have to cover it.
        c.target.colorTargetCount = 1;
        c.registers[0x2003]       = 5U << 16;
        accepted("an exported RT1 the draw does not bind keeps its format unread", c);
        c.spec.psRequirements = replaceText(requirements, "color_targets = [0]", "color_targets = [0, 1, 2, 3]");
        c.rebuild();
        accepted("exports of all four targets under one bound target", c);
        c.target.colorTargetCount = 2;
        refused("two bound targets under four exports read RT1's format", c, "second_target_format_unsupported");
        c.registers[0x2003] = 2U << 16;
        accepted("two bound targets under four exports", c);
        {
            // The recipe carries the second target: format from RB_COLOR1_INFO, mask from RB_COLOR_MASK bits 4..7.
            const auto savedMask = c.registers[0x2104];
            c.registers[0x2104]  = 0xB7;
            NativeDrawReplayRecipe recipe;
            const auto             two = build(c, recipe);
            UNSCOPED_INFO("two bound targets build: " + two.error);
            REQUIRE(two.built);
            const auto blends = NativeDrawReplayPsoBlends(recipe);
            REQUIRE((recipe.extraTargetCount == 1 && recipe.extraTargets[0].format == NativeDrawReplayTargetFormat::Rgb10a2 && recipe.extraTargets[0].blend.writeMask == 0xB && recipe.blend.writeMask == 7));
            REQUIRE((blends.independent && blends.slots[0].writeMask == 7 && blends.slots[1].writeMask == 0xB && blends.slots[2].writeMask == 0 && blends.slots[3].writeMask == 0));
            // A one-target draw still refuses a mask beyond RT0's nibble.
            c.target.colorTargetCount = 1;
            NativeDrawReplayRecipe one;
            const auto             beyond = build(c, one);
            UNSCOPED_INFO("a mask beyond RT0 under one bound target: " + beyond.error);
            REQUIRE((!beyond.built && beyond.error == "unsupported gameplay blend or color-mask state"));
            c.target.colorTargetCount = 2;
            // RB_MODECONTROL 5 suppresses color writes on both targets.
            const auto savedMode    = c.registers[0x2208];
            const auto savedControl = c.registers[0x2202];
            c.registers[0x2208]     = 5;
            c.registers[0x2202]     = savedControl & ~8U;
            NativeDrawReplayRecipe depthMode;
            const auto             suppressed = build(c, depthMode);
            UNSCOPED_INFO("mode 5 with two bound targets: " + suppressed.error);
            REQUIRE(suppressed.built);
            REQUIRE((depthMode.blend.writeMask == 0 && depthMode.extraTargetCount == 1 && depthMode.extraTargets[0].blend.writeMask == 0));
            c.registers[0x2208] = savedMode;
            c.registers[0x2202] = savedControl;
            c.registers[0x2104] = savedMask;
        }
        {
            // One bound target under exports of all four: the PSO's other slots are inert.
            c.target.colorTargetCount = 1;
            c.registers[0x2104]       = 0x7;
            NativeDrawReplayRecipe recipe;
            const auto             one = build(c, recipe);
            UNSCOPED_INFO("one bound target under four exports builds: " + one.error);
            REQUIRE(one.built);
            const auto blends = NativeDrawReplayPsoBlends(recipe);
            REQUIRE((recipe.extraTargetCount == 0 && recipe.maskUnboundTargets && blends.independent && blends.slots[0].writeMask == 7));
            for (std::size_t slot = 1; slot < 4; ++slot)
                REQUIRE((blends.slots[slot].writeMask == 0 && !blends.slots[slot].enabled));
            // A catalog recipe repeats RT0's state, and the pipeline key tells the two apart.
            NativeDrawReplayRecipe catalog = recipe;
            catalog.maskUnboundTargets     = false;
            const auto catalogBlends       = NativeDrawReplayPsoBlends(catalog);
            REQUIRE((!catalogBlends.independent && catalogBlends.slots[2].writeMask == 7 && catalogBlends.slots[1] == catalog.blend));
            std::shared_ptr<const NativeDrawReplayAdmission> corpusAdmission, catalogAdmission;
            std::string                                      admitError;
            REQUIRE((AdmitNativeDrawReplayRecipe(NativeDrawReplayRecipe(recipe), corpusAdmission, admitError) && AdmitNativeDrawReplayRecipe(std::move(catalog), catalogAdmission, admitError)));
            UNSCOPED_INFO("masked and repeated slots are distinct pipeline states");
            REQUIRE(!(corpusAdmission->PipelineStateKey() == catalogAdmission->PipelineStateKey()));
            c.registers[0x2104] = 0xF;
        }
        c.spec.psRequirements = replaceText(requirements, "color_targets = [0]", "color_targets = [1, 2]");
        c.rebuild();
        c.target.colorTargetCount = 1;
        refused("a bound RT0 the pixel shader does not export", c, "corpus_pixel_outputs");
        c.target.colorTargetCount = 2;
        refused("bound targets of which RT0 is not exported", c, "corpus_pixel_outputs");
        c.spec.psRequirements = replaceText(requirements, "color_targets = [0]", "color_targets = [0, 2]");
        c.rebuild();
        refused("a bound RT1 the pixel shader does not export", c, "corpus_pixel_outputs");
        c.target.colorTargetCount = 3;
        refused("a bound target count past two", c, "corpus_pixel_outputs");
        c.target.colorTargetCount = 1;
        c.spec.psRequirements     = requirements;
        c.rebuild();
        c.registers[0x2001] = 3U << 20;
        refused("a color exponent bias outside k_2_10_10_10_FLOAT", c, "color_exponent_bias_unsupported");
        NativeCorpusSelection selection;
        c.registers[0x2001] = (4U << 16) | (3U << 20);
        accepted("the k_2_10_10_10_FLOAT exponent rule", c, &selection);
        UNSCOPED_INFO("the output scale of format 4 is 2^(bias - 5)");
        REQUIRE(selection.colorOutputScale == 0.25F);
        c.registers[0x2001] = (4U << 16) | (0x3DU << 20);
        accepted("a negative exponent bias", c, &selection);
        REQUIRE(selection.colorOutputScale == std::ldexp(1.0F, -3 - 5));
        std::cout << "Corpus draw: only alpha functions 4 and 6 build; unapplicable, depth-exporting and output-less pixel shaders, target formats and color bias refuse\n";
    }

    {
        // Descriptor LOD bias, effective c0.x, dimensions and descriptor table.
        auto spec           = baseSpec();
        spec.psRequirements = replaceText(replaceText(spec.psRequirements, "textures = []", "textures = [{ slot = 2, dimension = \"2d\" }]"), "zero_descriptor_bias_slots = []", "zero_descriptor_bias_slots = [2]");
        const auto table    = "[" + binding(2, 0, "2d") + "]";
        spec.psVariants     = { { textBytes("PSXX"), {}, false, false, table }, { textBytes("PSCC"), { 0 }, false, false, table } };
        Case c(spec);
        refused("a pair whose vertex variants lack the pair's table", c, "texture_binding_variant_missing");
        c.spec.vsVariants.push_back({ textBytes("VSTX"), {}, false, false, table });
        c.rebuild();
        NativeDrawReplayTexture cube;
        cube.dimension = NativeDrawReplayTextureDimension::TextureCube;
        NativeDrawReplayTexture flat;
        flat.dimension = NativeDrawReplayTextureDimension::Texture2D;
        NativeDrawReplaySampler sampler;
        c.bindings = { { 2, &flat, &sampler } };
        NativeCorpusSelection selection;
        accepted("a two-dimensional texture of the listed slot", c, &selection);
        UNSCOPED_INFO("the pair's table picks the vertex variant that carries it");
        REQUIRE((selection.vertexVariant == &c.pack->stages()[0].variants[1] && selection.textures.size() == 1 && selection.textures[0].descriptorIndex == 0));
        c.bindings = { { 2, &cube, &sampler } };
        refused("a cube texture where the shader samples a 2D slot", c, "texture_dimension_mismatch");
        c.bindings = { { 2, &flat, &sampler } };
        // Descriptor dword 4 bits 12..21 are the LOD bias.
        for (const std::uint32_t bias : { 1U << 12, 5U << 12, 1U << 21, 0x3FFU << 12 })
        {
            c.registers[0x4800 + 6 * 2 + 4] = bias;
            refused("a nonzero descriptor LOD bias on a listed slot", c, "descriptor_lod_bias_nonzero");
        }
        c.registers[0x4800 + 6 * 2 + 4] = (1U << 22) | 0xFFFU;
        accepted("bits outside 12..21 do not count", c);
        c.registers[0x4800 + 6 * 2 + 4] = 0;
        c.registers[0x4800 + 6 * 3 + 4] = 1U << 12;
        accepted("a descriptor bias on an unlisted slot", c);
        c.registers[0x4800 + 6 * 3 + 4] = 0;

        const auto base       = c.spec.psRequirements;
        c.spec.psRequirements = replaceText(base, "uses_loops = false\n", "uses_loops = false\neffective_ps_c0_x_bits = 1069547520\n");
        c.rebuild();
        c.registers[0x4400] = 0x3FC00000U;
        accepted("the canonical effective c0.x", c);
        c.registers[0x4400] = 0x3F800000U;
        refused("another effective c0.x", c, "effective_ps_c0_x_mismatch");
        c.registers[0x4400] = 0x3FC00000U;

        // The effective constants are the base file under the shader objects'
        // literal records, read from guest memory by the production reader: the
        // vertex stage's then the pixel stage's, each in order, so the last
        // record of c0.x wins. The recipe uploads what the draw selected on.
        // The recipe is built on a case without texture bindings, which the
        // replay would otherwise need extents for.
        auto upload           = baseSpec();
        upload.psRequirements = replaceText(upload.psRequirements, "uses_loops = false\n", "uses_loops = false\neffective_ps_c0_x_bits = 1069547520\n");
        Case       u(upload);
        const auto overlaid = [&](const std::vector<Literal>& pixelLiterals)
        {
            Guest guest;
            addShader(guest, 0x50000000, false, { { 0, { 0x11111111, 0, 0, 0 } } });
            addShader(guest, 0x50001000, true, pixelLiterals);
            std::vector<gd::ShaderLiteralRange>                  ranges;
            std::vector<std::pair<std::uint32_t, std::uint32_t>> vertexRegisters, pixelRegisters;
            std::string                                          error;
            const bool                                           vertexRead = gd::ReadShaderResourceLiterals(guest.reader(), 0x50000000, false, ranges, vertexRegisters, error);
            UNSCOPED_INFO("vertex literals: " + error);
            REQUIRE(vertexRead);
            const bool pixelRead = gd::ReadShaderResourceLiterals(guest.reader(), 0x50001000, true, ranges, pixelRegisters, error);
            UNSCOPED_INFO("pixel literals: " + error);
            REQUIRE(pixelRead);
            for (auto* target : { &c, &u })
            {
                target->registers[0x4400] = 0x3F000000;
                target->registers[0x4000] = 0;
                REQUIRE(gd::OverlayShaderLiterals(target->registers, vertexRegisters, pixelRegisters, error));
            }
        };
        const auto uploaded = [&](const char* name, std::uint32_t c0x)
        {
            NativeDrawReplayRecipe recipe;
            const auto             result = build(u, recipe);
            UNSCOPED_INFO(std::string(name) + ": " + result.error);
            REQUIRE(result.built);
            UNSCOPED_INFO(std::string(name) + ": the recipe uploads the overlaid constants, pixel c0.x " + std::to_string(word(recipe.pixelConstants, 0)) + ", vertex c0.x " + std::to_string(word(recipe.vertexConstants, 0)));
            REQUIRE((word(recipe.pixelConstants, 0) == c0x && word(recipe.vertexConstants, 0) == 0x11111111));
        };
        overlaid({ { 256, { 0x3F800000, 0, 0, 0 } }, { 256, { 0x3FC00000, 0, 0, 0 } } });
        accepted("a later literal record overriding an earlier one", c);
        uploaded("a later literal record", 0x3FC00000);
        overlaid({ { 256, { 0x3FC00000, 0, 0, 0 } }, { 256, { 0x3F800000, 0, 0, 0 } } });
        refused("the earlier literal record winning over a later one", c, "effective_ps_c0_x_mismatch");
        overlaid({ { 257, { 0x3FC00000, 0, 0, 0 } } });
        refused("a record that never reaches c0.x", c, "effective_ps_c0_x_mismatch");
        overlaid({ { 256, { 0x3FC00000, 0, 0, 0 } }, { 256, { 0x3F800000, 0, 0, 0 } }, { 256, { 0x3FC00000, 0, 0, 0 } } });
        accepted("three overlapping records, the last one canonical", c);
        uploaded("three overlapping records", 0x3FC00000);
        {
            // The reader keeps a vertex record out of the pixel half; a record
            // outside the constant file never reaches the overlay.
            Guest guest;
            addShader(guest, 0x50000000, false, { { 256, { 1, 2, 3, 4 } } });
            std::vector<gd::ShaderLiteralRange>                  ranges;
            std::vector<std::pair<std::uint32_t, std::uint32_t>> registers;
            std::string                                          error;
            UNSCOPED_INFO("a vertex record in the pixel half is refused by the reader");
            REQUIRE((!gd::ReadShaderResourceLiterals(guest.reader(), 0x50000000, false, ranges, registers, error) && error == "shader_literal_stage"));
            std::string                                                overlayError;
            const std::vector<std::pair<std::uint32_t, std::uint32_t>> none, outside{ { 0x4800, 1 } }, below{ { 0x3FFF, 1 } };
            UNSCOPED_INFO("a record outside the constant file is refused");
            REQUIRE((!gd::OverlayShaderLiterals(c.registers, none, outside, overlayError) && overlayError == "literal_register_range" && !gd::OverlayShaderLiterals(c.registers, below, none, overlayError)));
        }

        c.spec.psRequirements = base;
        c.rebuild();
        c.spec.vsRequirements = replaceText(c.spec.vsRequirements, "textures = []", "textures = [{ slot = 2, dimension = \"cube\" }]");
        c.spec.vsVariants     = { { textBytes("VSCT"), {}, false, false, "[" + binding(2, 0, "cube") + "]" } };
        c.rebuild();
        refused("a slot used with two dimensions", c, "texture_dimension_conflict");

        // A pair table that no variant carries.
        auto wide           = baseSpec();
        wide.psRequirements = replaceText(replaceText(wide.psRequirements, "textures = []", "textures = [{ slot = 2, dimension = \"2d\" }, { slot = 5, dimension = \"cube\" }]"), "zero_descriptor_bias_slots = []", "zero_descriptor_bias_slots = [2]");
        const auto both     = "[" + binding(2, 0, "2d") + ", " + binding(5, 1, "cube") + "]";
        wide.psVariants     = { { textBytes("PSXX"), {}, false, false, both }, { textBytes("PSCC"), { 0 }, false, false, both } };
        wide.vsVariants     = { { textBytes("VSXX") }, { textBytes("VSTX"), {}, false, false, table } };
        Case wideCase(wide);
        refused("a table the variants do not carry", wideCase, "texture_binding_variant_missing");

        // A 3D texture keeps its stage in the pack and refuses the draw.
        auto volume           = baseSpec();
        volume.psRequirements = replaceText(replaceText(volume.psRequirements, "textures = []", "textures = [{ slot = 4, dimension = \"3d\" }]"), "zero_descriptor_bias_slots = []", "zero_descriptor_bias_slots = [4]");
        Case volumeCase(volume);
        UNSCOPED_INFO("a pack with a 3d pixel texture still loads its stages");
        REQUIRE((volumeCase.pack->stages().size() == 2 && volumeCase.pack->stages()[1].requirements.volumeTextureSlots == std::vector<std::uint32_t>{ 4 } &&
                 volumeCase.pack->stages()[1].requirements.textures.empty()));
        refused("a draw that samples a 3d texture", volumeCase, "texture_3d_unsupported");

        // A 1D texture keeps its stage in the pack and refuses the draw whatever is bound.
        auto oneD            = baseSpec();
        oneD.psRequirements  = replaceText(replaceText(oneD.psRequirements, "textures = []", "textures = [{ slot = 2, dimension = \"1d\" }]"), "zero_descriptor_bias_slots = []", "zero_descriptor_bias_slots = [2]");
        const auto oneDTable = "[" + binding(2, 0, "1d") + "]";
        oneD.psVariants      = { { textBytes("PSXX"), {}, false, false, oneDTable }, { textBytes("PSCC"), { 0 }, false, false, oneDTable } };
        oneD.vsVariants      = { { textBytes("VSXX") }, { textBytes("VSTX"), {}, false, false, oneDTable } };
        Case oneDCase(oneD);
        UNSCOPED_INFO("a pack with a 1d pixel texture loads its stages and records the slot as 1d");
        REQUIRE((oneDCase.pack->stages().size() == 2 && oneDCase.pack->stages()[1].requirements.textures.size() == 1 &&
                 oneDCase.pack->stages()[1].requirements.textures[0].dimension == NativeDrawReplayTextureDimension::Texture1D));
        refused("a draw whose pixel stage fetches a 1d slot", oneDCase, "corpus_texture_1d");
        oneDCase.bindings = { { 2, &flat, &sampler } };
        refused("a 2d texture bound to a 1d slot", oneDCase, "corpus_texture_1d");
        oneDCase.bindings = { { 2, &cube, &sampler } };
        refused("a cube texture bound to a 1d slot", oneDCase, "corpus_texture_1d");

        // The same slot fetched as 1d by one stage and 2d by the other is the conflict.
        auto mixed           = baseSpec();
        mixed.psRequirements = oneD.psRequirements;
        mixed.psVariants     = oneD.psVariants;
        mixed.vsRequirements = replaceText(mixed.vsRequirements, "textures = []", "textures = [{ slot = 2, dimension = \"2d\" }]");
        mixed.vsVariants     = { { textBytes("VSXX"), {}, false, false, "[" + binding(2, 0, "2d") + "]" } };
        Case mixedCase(mixed);
        refused("a slot fetched as 1d and 2d", mixedCase, "texture_dimension_conflict");
        std::cout << "Corpus draw: descriptor LOD bias, ordered literal overlays for c0.x, texture dimension, 3d textures and the pair-scoped descriptor table refuse before building\n";
    }

    {
        // Wrapper variants and the clip plane.
        Case c;
        c.registers[0x2204] = 0x90000;
        c.registers[0x2206] = 0x400;
        refused("screen-space state without the wrapper variant", c, "screen_space_position_unpinned");
        c.spec.vsVariants = { { textBytes("VSXX") }, { textBytes("VSSS"), {}, true } };
        c.rebuild();
        c.registers[0x2204] = 0x90000;
        c.registers[0x2206] = 0x400;
        NativeCorpusSelection  selection;
        NativeDrawReplayRecipe recipe;
        const auto&            variants = c.pack->stages()[0].variants;
        accepted("screen-space state with the wrapper", c, &selection);
        UNSCOPED_INFO(build(c, recipe).error);
        REQUIRE((selection.screenSpacePosition && selection.vertexVariant == &variants[1] && build(c, recipe).built && recipe.sharedVertexShaderDxil == variants[1].dxil));
        c.registers[0x2204] = 0x80001;
        c.registers[0x2206] = 0x43F;
        refused("user-clip state without the wrapper variant", c, "user_clip_plane_unpinned");
        c.spec.vsVariants = { { textBytes("VSXX") }, { textBytes("VSSS"), {}, true }, { textBytes("VSUC"), {}, false, true } };
        c.rebuild();
        c.registers[0x2204] = 0x80001;
        c.registers[0x2388] = std::bit_cast<std::uint32_t>(1.0F);
        c.registers[0x238B] = std::bit_cast<std::uint32_t>(0.5F);
        const auto& wrapped = c.pack->stages()[0].variants;
        UNSCOPED_INFO(build(c, recipe).error);
        REQUIRE((build(c, recipe).built && recipe.sharedVertexShaderDxil == wrapped[2].dxil && word(recipe.sharedConstants, 464) == std::bit_cast<std::uint32_t>(1.0F) &&
                 word(recipe.sharedConstants, 476) == std::bit_cast<std::uint32_t>(0.5F) && recipe.sharedConstants.size() == kNativeCorpusSharedConstantBytes));
        c.registers[0x2204] = 0x80000;
        UNSCOPED_INFO("the ordinary state picks the plain variant and leaves the plane clear");
        REQUIRE((build(c, recipe).built && recipe.sharedVertexShaderDxil == wrapped[0].dxil && word(recipe.sharedConstants, 464) == 0));
        c.spec.vsVariants = { { textBytes("VSSS"), {}, true } };
        c.rebuild();
        refused("no vertex variant for the draw's wrapper", c, "vertex_variant_missing");
        std::cout << "Corpus draw: screen-space and user-clip wrappers select their variants; a missing wrapper refuses\n";
    }

    {
        // A depth-only draw runs no pixel shader.
        Case c;
        c.depthOnly();
        NativeDrawReplayRecipe recipe;
        UNSCOPED_INFO(c.makeError);
        REQUIRE(c.made);
        const auto result = build(c, recipe);
        UNSCOPED_INFO(result.error);
        REQUIRE(result.built);
        UNSCOPED_INFO("a pixel-less corpus draw writes depth only and owns an empty pixel payload");
        REQUIRE((recipe.depthOnly && recipe.pixelShaderHash == 0 && recipe.pixelShaderBytes().empty() && recipe.blend.writeMask == 0 &&
                 recipe.sharedVertexShaderDxil == c.pack->stages()[0].variants[0].dxil && word(recipe.sharedConstants, 500) == 0));
        UNSCOPED_INFO("without a pixel shader only the vertex words give the program");
        REQUIRE((c.draw.program() == 0x00130001U && c.draw.context() == 0));
        c.pixelWords = wordsOf(c.spec.psCode);
        c.sync();
        c.view.pixelMicrocode = c.pixelWords;
        {
            NativeCorpusSelection selection;
            std::string           error;
            UNSCOPED_INFO("a pixel shader with a depth-only draw is refused");
            REQUIRE((!SelectNativeCorpusVariants(c.view, c.draw, c.target, selection, error) && error == "depth_only_pixel_shader"));
        }
        c.pixelWords.clear();
        c.registers[0x2104] = 0xF;
        UNSCOPED_INFO("a color mask on a depth-only draw is refused by the shared state check");
        REQUIRE((!build(c, recipe).built && build(c, recipe).error == "depth_only_color_writes"));
        std::cout << "Corpus draw: a depth-only draw builds a pixel-less recipe and refuses pixel words and color writes\n";
    }

    {
        // Effective code and stage kinds.
        Case c;
        c.effective[0] ^= 1;
        refused("effective words that are not the resolver's", c, "corpus_effective_code_mismatch");
        c.effective[0] ^= 1;
        c.pixelWords[0] ^= 1;
        refused("pixel words that are not the pixel stage's", c, "corpus_pixel_mismatch");
        c.pixelWords[0] ^= 1;
        accepted("the repaired draw", c);
        std::cout << "Corpus draw: effective code and pixel words refuse when they are not the proved ones\n";
    }
}

namespace
{

struct Made
{
    bool                         ok = false;
    std::string                  error;
    std::uint64_t                vertex = 0, pixel = 0;
    std::string                  digest;
    std::vector<std::uint8_t>    code;
    std::array<std::uint32_t, 3> registers{};
    std::size_t                  fetches = 0, attributes = 0;
};

Made makeOnce(const NativeCorpusPack& pack, const gd::SolidDrawInputs& inputs, const gd::CorpusVertexIdentity& identity)
{
    Made             made;
    NativeCorpusDraw draw;
    made.ok = gd::MakeNativeCorpusDraw(pack, inputs, identity, draw, made.error);
    if (made.ok)
    {
        made.vertex = NativeCorpusStageHash(*draw.vertex());
        made.pixel  = draw.pixel() ? NativeCorpusStageHash(*draw.pixel()) : 0;
        made.digest = draw.effectiveDigest();
        made.code.assign(draw.effectiveCode().begin(), draw.effectiveCode().end());
        made.registers  = { draw.program(), draw.context(), draw.interpolators() };
        made.fetches    = draw.fetches().size();
        made.attributes = draw.attributes().size();
    }
    return made;
}

// A new thread has an empty memo, so this is what the build gives with no memo.
Made makeUncached(const NativeCorpusPack& pack, const gd::SolidDrawInputs& inputs, const gd::CorpusVertexIdentity& identity)
{
    Made        made;
    std::thread worker([&]
                       {
                           made = makeOnce(pack, inputs, identity);
                       });
    worker.join();
    return made;
}

bool sameMade(const Made& a, const Made& b)
{
    return a.ok == b.ok && a.error == b.error && a.vertex == b.vertex && a.pixel == b.pixel && a.digest == b.digest && a.code == b.code && a.registers == b.registers && a.fetches == b.fetches && a.attributes == b.attributes;
}

} // namespace

TEST_CASE("native_corpus_draw_memo_serves_only_identical_inputs", "[ctest][native-corpus-draw]")
{
    Case c;
    REQUIRE(c.made);
    const auto base = makeOnce(*c.pack, c.inputs, c.identity);
    REQUIRE(base.ok);

    // The draw is made, counted as a hit or a miss, and compared with a build that has no memo.
    const auto check = [&](const char* what, const gd::SolidDrawInputs& inputs, const gd::CorpusVertexIdentity& identity, bool hit, bool differs)
    {
        gd::TakeVertexShaderIdentityCounts();
        const auto got    = makeOnce(*c.pack, inputs, identity);
        const auto counts = gd::TakeVertexShaderIdentityCounts();
        const auto want   = makeUncached(*c.pack, inputs, identity);
        UNSCOPED_INFO(std::string(what) + ": " + got.error + " | " + want.error);
        REQUIRE(sameMade(got, want));
        UNSCOPED_INFO(std::string(what) + (hit ? ": a repeat is a hit" : ": a change is a miss"));
        REQUIRE((hit ? counts.hits == 1 && counts.misses == 0 : counts.hits == 0 && counts.misses == 1));
        UNSCOPED_INFO(std::string(what) + ": the change shows in the result");
        REQUIRE((!sameMade(got, base)) == differs);
    };
    const auto changed = [&](const char* what, const std::function<void(gd::SolidDrawInputs&, gd::CorpusVertexIdentity&)>& change, bool differs = true)
    {
        auto inputs   = c.inputs;
        auto identity = c.identity;
        change(inputs, identity);
        check(what, inputs, identity, false, differs);
    };
    const auto slot = [&](std::size_t site)
    {
        return std::size_t(c.pack->PreparedVertexStages()[0].fetchSlots()[site]) * 12;
    };

    check("an identical draw", c.inputs, c.identity, true, false);
    {
        // Equal bytes in other storage are the same draw.
        auto inputs   = c.inputs;
        auto identity = c.identity;
        inputs.pixelCode.shrink_to_fit();
        identity.vertexCode = Bytes(c.identity.vertexCode.begin(), c.identity.vertexCode.end());
        check("equal bytes elsewhere", inputs, identity, true, false);
    }

    changed("a fetch word that still resolves", [&](auto&, auto& identity)
            {
                const auto words = fetchWords(2, kXyzw, 6, 0, 3, 2);
                for (std::size_t lane = 0; lane < 3; ++lane)
                    storeBE32(identity.vertexCode, slot(1) + lane * 4, words[lane]);
            });
    changed("a fetch word the stage refuses", [&](auto&, auto& identity)
            {
                storeBE32(identity.vertexCode, slot(2), fetchWords(5, kXyzw, 6, kMini, 0, 2)[0]);
            });
    changed("a word outside every patch site", [](auto&, auto& identity)
            {
                identity.vertexCode[4 * 12] ^= 1;
            });
    changed("the last code byte", [](auto&, auto& identity)
            {
                identity.vertexCode.back() ^= 1;
            });
    changed("the metadata", [](auto&, auto& identity)
            {
                identity.vertexMetadata[9] ^= 1;
            });
    changed("a fetch record", [](auto&, auto& identity)
            {
                identity.fetchRecords[3] ^= 1;
            });
    changed("a fetch template", [](auto&, auto& identity)
            {
                identity.fetchTemplates[5] ^= 1;
            });
    changed("a definition table that was not read", [](auto&, auto& identity)
            {
                identity.definitionsRead = false;
            });
    changed("a definition table with a trailing word", [](auto&, auto& identity)
            {
                identity.definitions.trailingWords.push_back(1);
            });
    changed("a definition table with a header change", [](auto&, auto& identity)
            {
                identity.definitions.present = !identity.definitions.present;
                identity.definitions.header  = { 1, 2, 3, 4 };
            });
    changed("other pixel words", [](auto& inputs, auto&)
            {
                inputs.pixelCode[0] ^= 1;
            });
    changed("other pixel metadata", [](auto& inputs, auto&)
            {
                storeBE32(inputs.pixelMetadata, 24, 1);
            });
    changed("a draw with no pixel shader", [](auto& inputs, auto&)
            {
                inputs.pixelObject = 0;
                inputs.pixelCode.clear();
                inputs.pixelMetadata.clear();
            });
    changed("another stride", [](auto& inputs, auto&)
            {
                inputs.arguments.stride = 16;
            },
            false);
    changed("another variant", [](auto& inputs, auto&)
            {
                inputs.variant = 1;
            });
    changed("a bound declaration", [](auto& inputs, auto&)
            {
                inputs.declarationAddress = 0x40000000;
                inputs.declaration.assign(36, 0);
            });

    // The same inputs with other bytes in one of the declared tables.
    auto declared               = c.inputs;
    declared.declarationAddress = 0x40000000;
    declared.declaration.assign(36, 0);
    declared.swizzleTable.assign(16, 0);
    declared.formatTable.assign(64, 0);
    makeOnce(*c.pack, declared, c.identity);
    for (const auto which : { 0, 1, 2 })
    {
        auto inputs                                                            = declared;
        (which == 0 ? inputs.declaration : which == 1 ? inputs.swizzleTable
                                                      : inputs.formatTable)[7] = 0x31;
        gd::TakeVertexShaderIdentityCounts();
        const auto got    = makeOnce(*c.pack, inputs, c.identity);
        const auto counts = gd::TakeVertexShaderIdentityCounts();
        UNSCOPED_INFO("a change in table " + std::to_string(which) + " is a miss with the uncached result");
        REQUIRE((counts.misses == 1 && counts.hits == 0 && sameMade(got, makeUncached(*c.pack, inputs, c.identity))));
    }

    // A slot is chosen by a hash of the key and answers only for equal bytes, so a
    // rule left out of the comparison shows only when two keys share a slot. Many
    // variants of one part, each after the unchanged draw, meet its slot, so each is
    // compared with the uncached result.
    const auto flood = [&](const char* what, const gd::SolidDrawInputs& from, const std::function<void(gd::SolidDrawInputs&, gd::CorpusVertexIdentity&, unsigned)>& vary)
    {
        for (unsigned i = 0; i < 1500; ++i)
        {
            makeOnce(*c.pack, from, c.identity);
            auto inputs   = from;
            auto identity = c.identity;
            vary(inputs, identity, i);
            if (!sameMade(makeOnce(*c.pack, inputs, identity), makeUncached(*c.pack, inputs, identity)))
            {
                UNSCOPED_INFO(std::string(what) + " variant " + std::to_string(i) + " was answered by another draw's result");
                REQUIRE(false);
            }
        }
    };
    const auto flip = [](std::vector<std::uint8_t>& bytes, unsigned i)
    {
        bytes[i % bytes.size()] ^= static_cast<std::uint8_t>((i / bytes.size()) % 255 + 1);
    };
    flood("vertex code", c.inputs, [&](auto&, auto& identity, unsigned i)
          {
              flip(identity.vertexCode, i);
          });
    flood("vertex metadata", c.inputs, [&](auto&, auto& identity, unsigned i)
          {
              flip(identity.vertexMetadata, i);
          });
    flood("fetch records", c.inputs, [&](auto&, auto& identity, unsigned i)
          {
              flip(identity.fetchRecords, i);
          });
    flood("fetch templates", c.inputs, [&](auto&, auto& identity, unsigned i)
          {
              flip(identity.fetchTemplates, i);
          });
    flood("definitions", c.inputs, [](auto&, auto& identity, unsigned i)
          {
              identity.definitions.header[1] = i;
              identity.definitions.trailingWords.assign(i % 7, i);
              identity.definitionsRead = i % 5 != 0;
          });
    flood("pixel words", c.inputs, [&](auto& inputs, auto&, unsigned i)
          {
              flip(inputs.pixelCode, i);
          });
    flood("pixel metadata", c.inputs, [&](auto& inputs, auto&, unsigned i)
          {
              flip(inputs.pixelMetadata, i);
          });
    flood("variant", c.inputs, [](auto& inputs, auto&, unsigned i)
          {
              inputs.variant = i;
          });
    flood("stride", declared, [](auto& inputs, auto&, unsigned i)
          {
              inputs.arguments.stride = i;
          });
    flood("declaration", declared, [&](auto& inputs, auto&, unsigned i)
          {
              flip(inputs.declaration, i);
          });
    flood("swizzle table", declared, [&](auto& inputs, auto&, unsigned i)
          {
              flip(inputs.swizzleTable, i);
          });
    flood("format table", declared, [&](auto& inputs, auto&, unsigned i)
          {
              flip(inputs.formatTable, i);
          });

    {
        UNSCOPED_INFO("inputs past the bound are built every time, with the uncached result");
        auto identity = c.identity;
        identity.vertexCode.resize(80 * 1024);
        gd::TakeVertexShaderIdentityCounts();
        const auto got    = makeOnce(*c.pack, c.inputs, identity);
        const auto again  = makeOnce(*c.pack, c.inputs, identity);
        const auto counts = gd::TakeVertexShaderIdentityCounts();
        REQUIRE((counts.hits == 0 && counts.misses == 0 && sameMade(got, makeUncached(*c.pack, c.inputs, identity)) && sameMade(got, again)));
    }

    // One pack object reloaded with other contents never answers from the old
    // pack's entries, for the same inputs and the same object address.
    NativeCorpusPackOptions options;
    options.prepareVertex = &gd::PrepareCorpusVertexStage;
    std::string error;
    writeSpecPack(c.root, c.spec);
    REQUIRE(LoadNativeCorpusPack(c.root, *c.pack, error, options));
    check("the same pack loaded again", c.inputs, c.identity, false, false);
    check("the same pack loaded again, repeated", c.inputs, c.identity, true, false);
    c.spec.twinPixel = true;
    writeSpecPack(c.root, c.spec);
    REQUIRE(LoadNativeCorpusPack(c.root, *c.pack, error, options));
    check("a pack whose pixel stage is ambiguous", c.inputs, c.identity, false, true);
    REQUIRE(makeOnce(*c.pack, c.inputs, c.identity).error == "corpus_pixel_ambiguous");
    // Alternating packs fill the table with entries of both for the same inputs.
    for (unsigned i = 0; i < 400; ++i)
    {
        c.spec.twinPixel = i % 2 == 0;
        writeSpecPack(c.root, c.spec);
        REQUIRE(LoadNativeCorpusPack(c.root, *c.pack, error, options));
        const auto got = makeOnce(*c.pack, c.inputs, c.identity);
        REQUIRE(((got.error == "corpus_pixel_ambiguous") == c.spec.twinPixel && got.ok != c.spec.twinPixel));
    }
}
