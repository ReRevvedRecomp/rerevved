// The MRT prepass mesh and the menu backdrop served from a corpus pack. Every
// shader word, vertex, literal and texel here is synthetic: the families' real
// pixel words are pinned by digest, so each test names the digest of its own
// words and the registered admissions are checked only against the real digests.
#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/d3d12/native_texture_upload.h"
#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/scene_mesh_draw_adapter.h"
#include "logging_scope.hpp"
#include "native_corpus_fixture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <rex/graphics/xenos.h>

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

using Bytes = std::vector<std::uint8_t>;

void put(Bytes& bytes, std::size_t offset, std::uint32_t value)
{
    if (bytes.size() < offset + 4)
        bytes.resize(offset + 4);
    for (unsigned c = 0; c < 4; ++c)
        bytes[offset + c] = static_cast<std::uint8_t>(value >> (24 - c * 8));
}

std::uint32_t word(const Bytes& bytes, std::size_t offset)
{
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

struct FakeMemory
{
    struct Region
    {
        std::uint64_t address  = 0;
        bool          physical = false;
        Bytes         bytes;
    };

    std::vector<Region> regions;

    void Add(std::uint64_t address, bool physical, Bytes bytes)
    {
        regions.push_back({ address, physical, std::move(bytes) });
    }

    Bytes& At(std::uint64_t address, bool physical)
    {
        for (auto& region : regions)
            if (region.address == address && region.physical == physical)
                return region.bytes;
        throw std::runtime_error("no such fake region");
    }

    Bytes Read(std::uint64_t address, std::uint64_t size, bool physical)
    {
        for (const auto& region : regions)
            if (region.physical == physical && address >= region.address && address - region.address + size <= region.bytes.size())
                return { region.bytes.begin() + (address - region.address), region.bytes.begin() + (address - region.address + size) };
        return {};
    }
};

ReadMemory readerFor(FakeMemory& memory)
{
    return [&memory](std::uint64_t address, std::uint64_t size, bool physical)
    {
        return memory.Read(address, size, physical);
    };
}

// The shadow offset of a hardware register, as GuestDrawRegisters copies them.
std::uint32_t shadowOf(std::uint32_t reg)
{
    for (const auto& [from, to, count] : { std::array<std::uint32_t, 3>{ 0x2880, 0x2000, 16 }, { 0x28C0, 0x2080, 3 }, { 0x28CC, 0x2100, 21 }, { 0x2920, 0x2180, 5 }, { 0x2934, 0x2200, 12 }, { 0x29B8, 0x2300, 38 } })
        if (reg >= to && reg < to + count)
            return from + (reg - to) * 4;
    throw std::runtime_error("register has no shadow");
}

constexpr std::uint32_t kG = 0x50000000, kVs = 0x40010000, kPs = 0x40020000, kDeclaration = 0x40030000, kIndexBuffer = 0x40040000, kStack = 0x70000000;
// Physical: VS resource base (code at +0, literal values at +kLiteralOffset), PS
// resource base, indices, vertices and the texture base level.
constexpr std::uint32_t kVsResource = 0x00100000, kPsResource = 0x00200000, kIndices = 0x00300000, kVertices = 0x00400000, kTexture = 0x01000000;
constexpr std::uint32_t kLiteralOffset = 0x400, kAlphaReference = 0x3F000000;
// Declaration types: k_32_32_32_FLOAT, k_32_32_FLOAT, k_16_16 signed integer.
constexpr std::uint32_t kFloat3 = 0x001A23B9, kFloat2 = 0x002C23A5, kShort2 = 0x002C2319;
constexpr std::uint32_t kXyzw        = 0x688;
constexpr std::uint32_t kMemoryAlloc = 0xC6000000;

// The menu's VS literal words, distinct per dword and from the shadow's stale c252..c255.
std::uint32_t literalWord(std::uint32_t i)
{
    return 0x40000000U + i * 0x00010003U;
}

std::uint32_t staleWord(std::uint32_t i)
{
    return 0xDEAD0000U + i;
}

std::array<std::uint32_t, 6> textureFetch(bool bc2 = false)
{
    namespace xenos = rex::graphics::xenos;
    xenos::xe_gpu_texture_fetch_t fetch{};
    fetch.type           = xenos::FetchConstantType::kTexture;
    fetch.clamp_x        = xenos::ClampMode::kRepeat;
    fetch.clamp_y        = xenos::ClampMode::kClampToEdge;
    fetch.pitch          = (bc2 ? 2048 : 1024) / 32;
    fetch.format         = bc2 ? xenos::TextureFormat::k_DXT2_3 : xenos::TextureFormat::k_DXT1;
    fetch.endianness     = xenos::Endian::k8in16;
    fetch.base_address   = kTexture >> 12;
    fetch.size_2d.width  = bc2 ? 2047 : 1023;
    fetch.size_2d.height = bc2 ? 511 : 255;
    fetch.mag_filter     = xenos::TextureFilter::kLinear;
    fetch.min_filter     = xenos::TextureFilter::kLinear;
    fetch.mip_filter     = xenos::TextureFilter::kBaseMap;
    fetch.dimension      = xenos::DataDimension::k2DOrStacked;
    std::array<std::uint32_t, 6> words{};
    std::memcpy(words.data(), &fetch, sizeof(words));
    return words;
}

Bytes textureBytes(const std::array<std::uint32_t, 6>& fetch)
{
    NativeTextureMemoryRange range;
    std::string              error;
    UNSCOPED_INFO("synthetic texture range: " + error);
    REQUIRE(GetNativeTextureMemoryRange(fetch, range, error));
    Bytes bytes(range.size);
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<std::uint8_t>(i * 11 + 5);
    return bytes;
}

std::uint32_t textureAddress(const std::array<std::uint32_t, 6>& fetch)
{
    NativeTextureMemoryRange range;
    std::string              error;
    REQUIRE(GetNativeTextureMemoryRange(fetch, range, error));
    return range.address;
}

struct Element
{
    std::uint32_t offset = 0, type = 0, usage = 0, index = 0;
};

// One draw form: its vertex layout, and the words and metadata of its shader pair.
struct Form
{
    std::string                  family;
    bool                         menu   = false;
    std::uint32_t                stride = 0, vertexCount = 4, indexCount = 6;
    std::vector<Element>         elements;
    std::size_t                  vsBytes = 0, psBytes = 24;
    std::uint32_t                program = 0, context = 0, interpolators = 0;
    std::uint32_t                textures = 0;
    std::array<std::uint32_t, 6> fetch{};
    std::uint32_t                psSeed      = 0;
    std::uint32_t                psInputs    = 0;
    bool                         memexportVs = false, memexportPs = false;
};

std::uint32_t fixedWord(std::span<const std::pair<std::uint32_t, std::uint32_t>> fixed, std::uint32_t reg)
{
    return std::ranges::find(fixed, reg, &std::pair<std::uint32_t, std::uint32_t>::first)->second;
}

Form meshForm()
{
    Form form;
    form.family        = "mesh";
    form.stride        = kSceneMeshStride;
    form.elements      = { { 0, kFloat3, 0, 0 }, { 12, kFloat2, 5, 0 } };
    form.vsBytes       = 12 * (form.elements.size() + 2);
    form.program       = fixedWord(kSceneMeshFixedState, 0x2180);
    form.context       = fixedWord(kSceneMeshFixedState, 0x2181);
    form.interpolators = fixedWord(kSceneMeshFixedState, 0x2182);
    form.psSeed        = 0xA0000000;
    return form;
}

Form menuForm(bool bc2 = false)
{
    Form form;
    form.family        = "menu";
    form.menu          = true;
    form.stride        = kSceneMenuStride;
    form.elements      = { { 0, kFloat3, 0, 0 }, { 12, kFloat2, 5, 0 }, { 20, kFloat3, 3, 0 } };
    form.vsBytes       = 12 * (form.elements.size() + 2);
    form.program       = fixedWord(kSceneMenuFixedState, 0x2180);
    form.context       = fixedWord(kSceneMenuFixedState, 0x2181);
    form.interpolators = fixedWord(kSceneMenuFixedState, 0x2182);
    form.textures      = 1;
    form.fetch         = textureFetch(bc2);
    form.psSeed        = 0xB0000000;
    return form;
}

Bytes vsCode(const Form& form)
{
    Bytes         code(form.vsBytes);
    const auto    fetches  = std::uint32_t(form.elements.size());
    std::uint32_t sequence = 0;
    for (std::uint32_t i = 0; i < fetches; ++i)
        sequence |= 1U << (i * 2);
    const auto count = fetches + (form.psInputs ? 1 : 0);
    put(code, 0, 1 | count << 12 | sequence << 16);
    put(code, 4, 0x1000);
    if (form.psInputs)
        put(code, (fetches + 1) * 12, 1U << 15);
    if (form.memexportVs)
        put(code, 8, kMemoryAlloc);
    return code;
}

Bytes psCode(const Form& form)
{
    Bytes code(form.psBytes);
    for (std::size_t i = 0; i < code.size(); i += 4)
        put(code, i, form.psSeed + std::uint32_t(i));
    if (form.memexportPs)
    {
        put(code, 0, 0);
        put(code, 4, 0);
        put(code, 8, kMemoryAlloc);
    }
    return code;
}

// Vertex v's fixture values: distinct per vertex, element and component.
float floatValue(std::uint32_t v, std::uint32_t element, std::uint32_t component)
{
    return float(v * 4 + element * 16 + component) * 0.25F + 1.0F;
}

// The viewport words the guest keeps beside the registers it was set from.
void setViewport(Bytes& state)
{
    NativeDrawReplayViewport viewport;
    NativeDrawReplayScissor  scissor;
    std::string              error;
    UNSCOPED_INFO("synthetic viewport: " + error);
    REQUIRE(DecodeNativeGameplayViewportAndScissor(GuestDrawRegisters(state), viewport, scissor, error));
    for (unsigned i = 0; const float value : { viewport.x, viewport.y, viewport.width, viewport.height, viewport.minDepth, viewport.maxDepth })
        put(state, 0x3168 + i++ * 4, std::bit_cast<std::uint32_t>(value));
}

FakeMemory memoryFor(const Form& form)
{
    FakeMemory memory;
    auto       vs = vsCode(form);
    const auto ps = psCode(form);

    // VS object: header to 912, metadata at +0x100 + 872. The fetch templates write
    // r1..rN with an identity swizzle, in the code and in the object, as a corpus
    // draw's fetches may not write r0.
    Bytes vsHeader(912);
    put(vsHeader, 32, kVsResource);
    put(vsHeader, 896, 0x100);
    if (form.menu)
        put(vsHeader, 892, 0x200);
    Bytes vsMetadata(36 + form.elements.size() * 4 + (form.psInputs ? form.psInputs * 4 + 4 : 0));
    put(vsMetadata, 4, static_cast<std::uint32_t>(vs.size()));
    put(vsMetadata, 8, form.program);
    put(vsMetadata, 12, form.context);
    put(vsMetadata, 20, form.psInputs << 5);
    put(vsMetadata, 28, static_cast<std::uint32_t>(form.elements.size()));
    for (std::uint32_t i = 0; i < form.psInputs; ++i)
        put(vsMetadata, 36 + form.elements.size() * 4 + i * 4, 0x101 * (i + 1));
    if (form.psInputs)
        put(vsMetadata, 36 + form.elements.size() * 4 + form.psInputs * 4, 0x1000 | std::uint32_t(form.elements.size() + 1));
    for (std::uint32_t i = 0; i < form.elements.size(); ++i)
    {
        put(vsMetadata, 36 + i * 4, (form.elements[i].index << 16) | (form.elements[i].usage << 12) | (i + 1));
        for (const auto& [at, value] : { std::pair<std::size_t, std::uint32_t>{ 0, (1U << 19) | ((i + 1) << 12) }, { 4, kXyzw }, { 8, 0 } })
        {
            put(vs, (i + 1) * 12 + at, value);
            put(vsHeader, 68 + i * 12 + at, value);
        }
    }
    memory.Add(kVsResource, true, vs);
    memory.Add(kVs, false, vsHeader);
    memory.Add(kVs + 0x100 + 872, false, vsMetadata);
    if (form.menu)
    {
        // The one literal record 0x826ADB98 loads: c252..c255, then the list terminators and one trailing word.
        Bytes table(40);
        put(table, 16, 20);
        put(table, 20, (252U << 16) | 16U);
        put(table, 24, kLiteralOffset);
        memory.Add(kVs + 0x200 + 872, false, table);
        Bytes values;
        for (std::uint32_t i = 0; i < 16; ++i)
            put(values, i * 4, literalWord(i));
        memory.Add(kVsResource + kLiteralOffset, true, values);
    }

    Bytes psHeader(68), psMetadata(32 + form.psInputs * 4);
    put(psHeader, 24, kPsResource);
    put(psHeader, 64, 0x100);
    put(psMetadata, 4, static_cast<std::uint32_t>(ps.size()));
    put(psMetadata, 24, form.interpolators);
    put(psMetadata, 20, form.psInputs << 5);
    for (std::uint32_t i = 0; i < form.psInputs; ++i)
        put(psMetadata, 32 + i * 4, 0x11110000 + i * 0x101);
    memory.Add(kPsResource, true, ps);
    memory.Add(kPs, false, psHeader);
    memory.Add(kPs + 0x100 + 40, false, psMetadata);

    Bytes declaration(52 + form.elements.size() * 12);
    put(declaration, 24, static_cast<std::uint32_t>(form.elements.size()));
    for (std::size_t i = 0; i < form.elements.size(); ++i)
    {
        put(declaration, 52 + i * 12, form.elements[i].offset);
        put(declaration, 52 + i * 12 + 4, form.elements[i].type);
        declaration[52 + i * 12 + 9]  = static_cast<std::uint8_t>(form.elements[i].usage);
        declaration[52 + i * 12 + 10] = static_cast<std::uint8_t>(form.elements[i].index);
    }
    memory.Add(kDeclaration, false, declaration);
    memory.Add(0x82091394, false, Bytes(16));
    memory.Add(0x820913A8, false, Bytes(64));

    Bytes vertices(std::size_t(form.vertexCount) * form.stride);
    for (std::uint32_t v = 0; v < form.vertexCount; ++v)
        for (std::uint32_t e = 0; e < form.elements.size(); ++e)
            for (std::uint32_t c = 0; c < (form.elements[e].type == kFloat3 ? 3U : 2U); ++c)
                put(vertices, v * form.stride + form.elements[e].offset + c * 4, std::bit_cast<std::uint32_t>(floatValue(v, e, c)));
    memory.Add(kVertices, true, vertices);

    // Index buffer object: big-endian 16-bit indices (endian 1) at kIndices.
    Bytes indexBuffer(32), indices;
    put(indexBuffer, 0, 0x20000000);
    put(indexBuffer, 24, kIndices);
    memory.Add(kIndexBuffer, false, indexBuffer);
    for (const std::uint16_t index : { 0, 1, 2, 2, 1, 3 })
        indices.insert(indices.end(), { std::uint8_t(index >> 8), std::uint8_t(index) });
    memory.Add(kIndices, true, indices);

    // The device shadow: bindings, fixed state, the vertex and texture fetches, constants, viewport.
    Bytes state(0x3500);
    put(state, 0x3194, kPs);
    put(state, 0x3198, kVs);
    put(state, 0x2E2C, kDeclaration);
    put(state, 0x3094, kIndexBuffer);
    state[0x30F0] = static_cast<std::uint8_t>(form.stride / 4);
    put(state, 0x778, kVertices | 3);
    put(state, 0x77C, (std::uint32_t(vertices.size()) / 4) << 2 | 2);
    if (form.menu)
    {
        for (std::size_t i = 0; i < 6; ++i)
            put(state, 0x480 + i * 4, form.fetch[i]);
        memory.Add(textureAddress(form.fetch), true, textureBytes(form.fetch));
    }
    for (const auto& [reg, value] : form.menu ? std::span<const std::pair<std::uint32_t, std::uint32_t>>(kSceneMenuFixedState) : std::span<const std::pair<std::uint32_t, std::uint32_t>>(kSceneMeshFixedState))
        put(state, shadowOf(reg), value);
    if (form.menu)
        put(state, shadowOf(0x210E), kAlphaReference);
    // VS constants c0..c255: c252..c255 hold stale words that the literal replaces.
    for (std::uint32_t i = 0; i < 1024; ++i)
        put(state, 0x780 + i * 4, i >= 1008 ? staleWord(i) : 0x3E000000U + i);
    setViewport(state);
    memory.Add(kG, false, state);
    return memory;
}

NativeDrawSubmission submissionFor(const Form& form)
{
    NativeDrawSubmission submission;
    submission.hook      = NativeDrawHook::IndexedBuffer;
    submission.caller    = kSceneMeshDrawCaller;
    submission.stack     = kStack;
    submission.arguments = { kG, 4, 0, 0, form.indexCount, 0, 0, 0 };
    return submission;
}

// Pack directories the tests made, removed when they end.
struct PackRoots
{
    std::vector<std::filesystem::path> roots;

    ~PackRoots()
    {
        for (const auto& root : roots)
        {
            std::error_code ignored;
            std::filesystem::remove_all(root, ignored);
        }
    }
};

PackRoots* gRoots = nullptr;

struct PackOptions
{
    std::string contract;
    // The pixel stage's texture slots, and whether it needs a zero descriptor bias.
    std::vector<std::uint32_t> pixelSlots;
    bool                       zeroBias  = false;
    bool                       pair      = true;
    bool                       miniFetch = false, predicatedFetch = false, sharedDestination = false;
    // The pixel stage's exported color targets and implemented alpha functions, when not the form's.
    std::optional<std::string> colorTargets;
    std::optional<std::string> alphaFunctions;
};

// A pack of the form's own stages, from the words and metadata its synthetic memory holds.
std::filesystem::path writePack(const Form& form, const PackOptions& options = {})
{
    auto       memory   = memoryFor(form);
    const auto vsWords  = memory.At(kVsResource, true);
    const auto psWords  = memory.At(kPsResource, true);
    const auto metadata = memory.At(kVs + 0x100 + 872, false);
    const auto root     = corpus_fixture::freshRoot("corpus-mesh-menu");
    if (gRoots)
        gRoots->roots.push_back(root);

    std::vector<std::uint32_t> header, records;
    for (std::size_t i = 0; i < 9; ++i)
        header.push_back(word(metadata, i * 4));
    for (std::size_t i = 0; i < header[7]; ++i)
        records.push_back(word(metadata, 36 + i * 4));
    std::vector<std::uint32_t> interpolators, inputRegisters;
    std::string                lists;
    for (std::uint32_t i = 0; i < form.psInputs; ++i)
    {
        interpolators.push_back(word(metadata, 36 + records.size() * 4 + i * 4));
        lists += std::string(i ? ", " : "") + "[" + std::to_string(word(metadata, 36 + (records.size() + form.psInputs) * 4)) + "]";
        inputRegisters.push_back((word(memory.At(kPs + 0x100 + 40, false), 32 + i * 4) >> 8) & 15);
    }
    // The inputs a multisampled draw samples at the centroid.
    std::vector<std::uint32_t> centroid;
    const auto                 control = (form.context >> 2) & 3;
    for (const auto reg : inputRegisters)
        if (control == 0 || (control == 2 && !((form.interpolators >> (16 + reg)) & 1)))
            centroid.push_back(reg);
    std::string sites;
    for (std::size_t i = 0; i < records.size(); ++i)
        sites += std::string(i ? ", " : "") + "{ slot = " + std::to_string(i + 1) + ", destination_register = " + std::to_string(options.sharedDestination ? 1 : i + 1) +
                 ", mini_fetch = " + (options.miniFetch && !i ? "true" : "false") + ", predicated = " + (options.predicatedFetch && !i ? "true" : "false") + ", predicate_condition = false }";
    std::string registers;
    for (std::size_t i = 0; i < records.size(); ++i)
        registers += std::string(i ? ", " : "") + std::to_string(i + 1);
    std::string definitions = "present = false\nheader = [0, 0, 0, 0]\ntrailing_words = []\nfloats = []\nint4 = []\n";
    if (form.menu)
    {
        std::vector<std::uint32_t> values;
        for (std::uint32_t i = 0; i < 16; ++i)
            values.push_back(literalWord(i));
        definitions = "present = true\nheader = [0, 0, 0, 0]\ntrailing_words = [0]\nfloats = [{ register = 252, values = " + corpus_fixture::list(values) + " }]\nint4 = []\n";
    }
    const std::string reconstruction = "[reconstruction]\nheader = " + corpus_fixture::list(header) + "\nfield_words = []\nfetch_records = " + corpus_fixture::list(records) +
                                       "\ninterpolators = " + corpus_fixture::list(interpolators) + "\nlinkage_lists = [" + lists + "]\n[reconstruction.definitions]\n" + definitions;

    const auto                 vsCodeDigest = corpus_fixture::putObject(root, vsWords, ".ucode.be.bin");
    const auto                 psCodeDigest = corpus_fixture::putObject(root, psWords, ".ucode.be.bin");
    const auto                 vsBody       = corpus_fixture::putObject(root, corpus_fixture::textBytes("FVS0"), ".dxil");
    const auto                 psBody       = corpus_fixture::putObject(root, corpus_fixture::textBytes("FPS0"), ".dxil");
    const std::string          identity     = "schema_version = 1\ncontainer_sha256 = \"" + std::string(64, '1') + "\"\ntranslation_sha256 = \"" + std::string(64, '2') + "\"\n";
    std::string                textures, bindings;
    std::vector<std::uint32_t> listed = options.pixelSlots;
    if (listed.empty())
        for (std::uint32_t i = 0; i < form.textures; ++i)
            listed.push_back(i);
    for (std::size_t i = 0; i < listed.size(); ++i)
    {
        textures += std::string(i ? ", " : "") + "{ slot = " + std::to_string(listed[i]) + ", dimension = \"2d\" }";
        bindings += std::string(i ? ", " : "") + "{ slot = " + std::to_string(listed[i]) + ", descriptor_index = " + std::to_string(i) + ", dimension = \"2d\" }";
    }
    const std::string targets = options.colorTargets.value_or(form.menu ? "[0]" : "[0, 1]");
    corpus_fixture::writeText(root / "stages" / "vs-main" / "stage.toml",
                              identity + "id = \"vs-main\"\nstage = \"vs\"\nword_sha256 = \"" + IndexedBufferMicrocodeWordDigest(vsWords) + "\"\ncode_sha256 = \"" + vsCodeDigest +
                                  "\"\n[[variants]]\ndxil = \"" + vsBody + "\"\ntexture_bindings = [" + bindings + "]\n" +
                                  (bindings.empty() ? std::string() : "[[variants]]\ndxil = \"" + vsBody + "\"\ntexture_bindings = []\n") +
                                  "[requirements]\nuses_loops = false\ntextures = []\nzero_descriptor_bias_slots = []\nvertex_texture_fetch = false\nfetch_destination_registers = [" +
                                  registers + "]\nfetch_sites = [" + sites + "]\nexport_sites = []\n" + reconstruction);
    corpus_fixture::writeText(root / "stages" / "ps-main" / "stage.toml",
                              identity + "id = \"ps-main\"\nstage = \"ps\"\nword_sha256 = \"" + IndexedBufferMicrocodeWordDigest(psWords) + "\"\ncode_sha256 = \"" + psCodeDigest +
                                  "\"\n[[variants]]\ndxil = \"" + psBody + "\"\ncentroid_inputs = " + corpus_fixture::list(centroid) + "\ntexture_bindings = [" + bindings + "]\n[requirements]\nuses_loops = false\ntextures = [" + textures +
                                  "]\nzero_descriptor_bias_slots = " + (options.zeroBias ? corpus_fixture::list(listed) : std::string("[]")) +
                                  "\ninputs = " + corpus_fixture::list(inputRegisters) + "\ncolor_targets = " + targets + "\ndepth = false\nalpha_test_applicable = true\nsupported_alpha_functions = " +
                                  options.alphaFunctions.value_or("[4, 6]") + "\n");
    corpus_fixture::writeText(root / form.family / "family.toml",
                              "schema_version = 1\nfamily = \"" + form.family + "\"\ncontract = \"" + (options.contract.empty() ? form.family + ".corpus.v1" : options.contract) +
                                  "\"\nstages = [\"vs-main\", \"ps-main\"]\n" + (options.pair ? "pairs = [{ vertex = \"vs-main\", pixel = \"ps-main\" }]\n" : ""));
    corpus_fixture::writeText(root / "pack.toml", corpus_fixture::packToml("[\"vs-main\", \"ps-main\"]", "[\"" + form.family + "\"]"));
    return root;
}

std::shared_ptr<NativeCorpusPack> loadPack(const std::filesystem::path& root)
{
    auto                    pack = std::make_shared<NativeCorpusPack>();
    NativeCorpusPackOptions options;
    options.prepareVertex = &PrepareCorpusVertexStage;
    std::string error;
    const bool  loaded = LoadNativeCorpusPack(root, *pack, error, options);
    UNSCOPED_INFO("the pack loads: " + error);
    REQUIRE(loaded);
    return pack;
}

// The form's pixel digest, which its reader recognizes in place of the retail words' digest.
std::string digestOf(const Form& form)
{
    return IndexedBufferMicrocodeWordDigest(psCode(form));
}

struct Parts
{
    std::shared_ptr<NativeCorpusPack> pack;
    NativeCorpusFamily                family;
};

Parts partsFor(const Form& form, const PackOptions& options = {})
{
    Parts parts;
    parts.pack   = loadPack(writePack(form, options));
    parts.family = *parts.pack->FindFamily(form.family);
    return parts;
}

NativeDrawFamily familyFor(const Form& form, std::shared_ptr<const NativeCorpusPack> pack, ReadMemory read)
{
    return form.menu ? MakeSceneMenuCorpusDrawFamily(std::move(read), std::move(pack), digestOf(form)) : MakeSceneMeshCorpusDrawFamily(std::move(read), std::move(pack), digestOf(form));
}

struct Outcome
{
    NativeDrawFamilyResult result = NativeDrawFamilyResult::NotMine;
    NativeDrawReplayRecipe recipe;
    std::string            detail;
};

Outcome callFamily(const Form& form, const std::shared_ptr<const NativeCorpusPack>& pack, FakeMemory& memory)
{
    Outcome    outcome;
    const auto family = familyFor(form, pack, readerFor(memory));
    outcome.result    = family(submissionFor(form), outcome.recipe, outcome.detail);
    UNSCOPED_INFO("family detail: " + outcome.detail);
    return outcome;
}

IndexedBufferDrawInputs readInputs(const Form& form, FakeMemory& memory, bool corpus = true)
{
    IndexedBufferDrawInputs                       inputs;
    std::string                                   error;
    const std::string                             digest = digestOf(form);
    const std::array<IndexedBufferPixelShader, 1> shaders{ { { digest, 0 } } };
    const bool                                    read = ReadIndexedBufferDrawInputs(submissionFor(form), readerFor(memory), shaders, inputs, error, form.menu ? IndexedBufferForm::Menu : IndexedBufferForm::Prepass, {}, {}, corpus);
    UNSCOPED_INFO("synthetic inputs: " + error);
    REQUIRE((read && inputs.inputsComplete));
    return inputs;
}

CorpusVertexIdentity identityOf(FakeMemory& memory)
{
    CorpusVertexIdentity identity;
    std::string          error;
    UNSCOPED_INFO("the identity reads: " + error);
    REQUIRE(ReadCorpusVertexIdentity(kG, readerFor(memory), identity, error));
    return identity;
}

struct DirectBuild
{
    bool                   built = false;
    NativeDrawReplayRecipe recipe;
    std::string            detail;
    unsigned               identityReads = 0;
};

DirectBuild buildDirect(const Form& form, const Parts& parts, FakeMemory& memory, const std::function<void(CorpusVertexIdentity&)>& edit = {}, const std::function<void(IndexedBufferDrawInputs&)>& editInputs = {})
{
    DirectBuild                      result;
    const NativeCorpusIdentitySource source = [&](CorpusVertexIdentity& identity, std::string& error)
    {
        ++result.identityReads;
        error.clear();
        identity = identityOf(memory);
        if (edit)
            edit(identity);
        return true;
    };
    auto inputs = readInputs(form, memory);
    if (editInputs)
        editInputs(inputs);
    result.built = form.menu ? BuildSceneMenuCorpusDraw(inputs, source, *parts.pack, parts.family, result.recipe, result.detail)
                             : BuildSceneMeshCorpusDraw(inputs, source, *parts.pack, parts.family, result.recipe, result.detail);
    UNSCOPED_INFO("build detail: " + result.detail);
    return result;
}

bool startsWith(const std::string& text, const std::string& prefix)
{
    return text.starts_with(prefix);
}

std::array<float, 4> slotOf(const NativeDrawReplayRecipe& recipe, std::uint32_t v, std::uint32_t attribute)
{
    std::array<float, 4> slot{};
    std::memcpy(slot.data(), recipe.vertexBytes().data() + std::size_t(v) * recipe.vertexStrideBytes + attribute * 16, sizeof(slot));
    return slot;
}

// Every vertex's decoded values against the fixture values written to its guest bytes.
void requireDecoded(const Form& form, const NativeDrawReplayRecipe& recipe)
{
    UNSCOPED_INFO("the recipe has one slot per attribute");
    REQUIRE((recipe.vertexAttributeCount == form.elements.size() && recipe.vertexStrideBytes == form.elements.size() * 16));
    for (std::uint32_t v = 0; v < form.vertexCount; ++v)
        for (std::uint32_t e = 0; e < form.elements.size(); ++e)
        {
            const auto slot = slotOf(recipe, v, e);
            INFO("vertex " << v << " attribute " << e << " decoded " << slot[0] << " " << slot[1] << " " << slot[2]);
            for (std::uint32_t c = 0; c < (form.elements[e].type == kFloat3 ? 3U : 2U); ++c)
                REQUIRE(slot[c] == floatValue(v, e, c));
        }
    const std::array<std::uint32_t, 6> expected{ 0, 1, 2, 2, 1, 3 };
    UNSCOPED_INFO("the recipe holds the draw's own indices");
    REQUIRE((recipe.indexSpan().size() == expected.size() && std::ranges::equal(recipe.indexSpan(), expected)));
}

std::uint32_t constantWord(const NativeDrawReplayRecipe& recipe, std::uint32_t index)
{
    std::uint32_t value = 0;
    REQUIRE(recipe.vertexConstants.size() >= (index + 1) * 4);
    std::memcpy(&value, recipe.vertexConstants.data() + index * 4, sizeof(value));
    return value;
}

// ---------------------------------------------------------------------------

void builds(const Form& form)
{
    const auto parts  = partsFor(form);
    auto       memory = memoryFor(form);
    const auto out    = callFamily(form, parts.pack, memory);
    UNSCOPED_INFO(form.family + " builds from the pack");
    REQUIRE((out.result == NativeDrawFamilyResult::Built && out.detail.empty()));
    const auto& recipe = out.recipe;
    UNSCOPED_INFO("the recipe runs the pack's own stages on the full 1280x720 target");
    REQUIRE((recipe.vertexShaderHash == NativeCorpusStageHash(*parts.pack->FindStage("vs-main")) && recipe.pixelShaderHash == NativeCorpusStageHash(*parts.pack->FindStage("ps-main")) &&
             recipe.width == 1280 && recipe.height == 720));
    requireDecoded(form, recipe);
    UNSCOPED_INFO("the texture mask names the sampled slots");
    REQUIRE(recipe.textureMask == (1U << form.textures) - 1);
    if (!form.menu)
    {
        // RT1 is the 2_10_10_10 target; the guest's color mask nibbles pick each target's write mask.
        const auto& blend = recipe.extraTargets[0].blend;
        UNSCOPED_INFO("target 1 blends as target 0 under the pinned ONE/ZERO factors");
        REQUIRE((blend == [&]
                     {
                         auto expected      = recipe.blend;
                         expected.writeMask = blend.writeMask;
                         return expected;
                     }() &&
                 blend.sourceColor == NativeDrawReplayBlendFactor::One && blend.destinationColor == NativeDrawReplayBlendFactor::Zero && blend.colorOp == NativeDrawReplayBlendOp::Add && blend.sourceAlpha == NativeDrawReplayBlendFactor::One && blend.destinationAlpha == NativeDrawReplayBlendFactor::Zero && blend.alphaOp == NativeDrawReplayBlendOp::Add));
        UNSCOPED_INFO("the prepass writes a second target");
        REQUIRE((recipe.extraTargetCount == 1 && recipe.extraTargets[0].format == NativeDrawReplayTargetFormat::Rgb10a2 && recipe.extraTargets[0].blend.writeMask == 0xF &&
                 recipe.blend.writeMask == 0xF));
        return;
    }
    UNSCOPED_INFO("the menu writes one target");
    REQUIRE(recipe.extraTargetCount == 0);
    NativeDrawReplayTexture expected;
    std::string             error;
    REQUIRE(DecodeNativeTexture(form.fetch, textureBytes(form.fetch), expected, error));
    const auto& bound = recipe.textures[0];
    UNSCOPED_INFO("the bound texture is the decode of this draw's own bytes");
    REQUIRE((bound.width == expected.width && bound.height == expected.height && bound.format == expected.format && std::ranges::equal(bound.payloadBytes(), expected.payloadBytes())));
    // c252..c255 come from the literal record, the other constants from the shadow.
    for (std::uint32_t i = 0; i < 16; ++i)
    {
        INFO("constant dword " << i);
        REQUIRE(constantWord(recipe, 1008 + i) == literalWord(i));
    }
    UNSCOPED_INFO("a constant outside the record keeps the shadow's value");
    REQUIRE(constantWord(recipe, 1007) == 0x3E000000U + 1007);
}

// The draw's own captured identity must be the fresh one, field by field.
void staleIdentity(const Form& form)
{
    const auto        parts  = partsFor(form);
    auto              memory = memoryFor(form);
    const std::string stale  = "scene_mesh_corpus_identity_stale";
    {
        const auto fresh = buildDirect(form, parts, memory);
        UNSCOPED_INFO("the fresh identity builds");
        REQUIRE((fresh.built && fresh.identityReads == 1));
    }
    std::vector<std::pair<const char*, std::function<void(CorpusVertexIdentity&)>>> edits{
        { "microcode", [](CorpusVertexIdentity& identity)
          {
              identity.vertexCode[20] ^= 1;
          } },
        { "fetch records", [](CorpusVertexIdentity& identity)
          {
              identity.fetchRecords[1] ^= 1;
          } },
        { "fetch templates", [](CorpusVertexIdentity& identity)
          {
              identity.fetchTemplates[7] ^= 1;
          } },
        { "metadata", [](CorpusVertexIdentity& identity)
          {
              identity.vertexMetadata[10] ^= 1;
          } },
        { "literal pass", [](CorpusVertexIdentity& identity)
          {
              identity.definitionsRead = false;
          } },
    };
    if (form.menu)
    {
        edits.push_back({ "literal values", [](CorpusVertexIdentity& identity)
                          {
                              identity.definitions.floats[0].values[5] ^= 1;
                          } });
        edits.push_back({ "literal register", [](CorpusVertexIdentity& identity)
                          {
                              identity.definitions.floats[0].registerIndex = 251;
                          } });
        edits.push_back({ "trailing words", [](CorpusVertexIdentity& identity)
                          {
                              identity.definitions.trailingWords.push_back(1);
                          } });
    }
    else
    {
        edits.push_back({ "literal table presence", [](CorpusVertexIdentity& identity)
                          {
                              identity.definitions.present = true;
                          } });
        edits.push_back({ "literal values", [](CorpusVertexIdentity& identity)
                          {
                              identity.definitions.floats.push_back({ 0, { 1, 2, 3, 4 } });
                          } });
    }
    for (const auto& [name, edit] : edits)
    {
        const auto out = buildDirect(form, parts, memory, edit);
        UNSCOPED_INFO(std::string("an identity with other ") + name + " is refused");
        REQUIRE((!out.built && out.detail == stale));
    }
    // The draw's own captured shader objects answer for it: the live binding may
    // change once the inputs are read, and must not change the draw.
    auto       live                         = memoryFor(form);
    auto       flipped                      = false;
    const auto base                         = readerFor(live);
    ReadMemory flipping                     = base;
    static_cast<GuestMemoryRead&>(flipping) = [&](std::uint64_t address, std::uint64_t size, bool physical) -> GuestBytes
    {
        auto bytes = base(address, size, physical);
        if (!flipped && !physical && address == kG && size == 0x3500)
        {
            flipped = true;
            put(live.At(kG, false), 0x3198, 0x1234);
        }
        return bytes;
    };
    const auto             family = familyFor(form, parts.pack, flipping);
    NativeDrawReplayRecipe recipe;
    std::string            detail;
    const auto             result = family(submissionFor(form), recipe, detail);
    UNSCOPED_INFO("a binding changed after the snapshot does not change the draw: " + detail);
    REQUIRE((flipped && result == NativeDrawFamilyResult::Built));
}

const auto breakPrimitive = [](IndexedBufferDrawInputs& inputs)
{
    inputs.primitive = 6;
};

// Several errors at once are named in the catalog's order, and an earlier
// refusal comes before the identity is read.
void errorOrder(const Form& form)
{
    const auto parts = partsFor(form);
    {
        auto       memory = memoryFor(form);
        const auto early  = buildDirect(form, parts, memory, {}, breakPrimitive);
        UNSCOPED_INFO("the tuple is refused at the catalog's place: " + early.detail);
        REQUIRE((!early.built && early.identityReads == 0U && early.detail == "scene_mesh_unsupported_draw_tuple"));
        // Tuple, then zpass shadow, then the fetch count, in the catalog's order.
        const auto both = buildDirect(form, parts, memory, {}, [](IndexedBufferDrawInputs& inputs)
                                      {
                                          breakPrimitive(inputs);
                                          inputs.state[0x2ABC] |= 0x40;
                                          inputs.declaration.resize(12);
                                      });
        UNSCOPED_INFO("the tuple comes before the zpass check: " + both.detail);
        REQUIRE((!both.built && both.identityReads == 0 && both.detail == "scene_mesh_unsupported_draw_tuple"));
        const auto zpass = buildDirect(form, parts, memory, {}, [](IndexedBufferDrawInputs& inputs)
                                       {
                                           inputs.state[0x2ABC] |= 0x40;
                                           inputs.declaration.resize(12);
                                       });
        UNSCOPED_INFO("the zpass check comes before the fetch count: " + zpass.detail);
        REQUIRE((!zpass.built && zpass.identityReads == 0 && zpass.detail == "scene_mesh_conditional_or_recorded_shader"));
        const auto count = buildDirect(form, parts, memory, {}, [](IndexedBufferDrawInputs& inputs)
                                       {
                                           inputs.declaration.resize(12);
                                       });
        UNSCOPED_INFO("the fetch count is named: " + count.detail);
        REQUIRE((!count.built && count.identityReads == 0 && count.detail == "scene_mesh_fetch_count"));
    }
    {
        // A bad declaration offset and a bad fixed-state register: the offset, with no identity read.
        auto memory = memoryFor(form);
        put(memory.At(kDeclaration, false), 52 + 12, form.elements[1].offset + 2);
        put(memory.At(kG, false), shadowOf(0x2101), 5);
        const auto out = buildDirect(form, parts, memory);
        UNSCOPED_INFO("the offset comes before the identity and the fixed state: " + out.detail);
        REQUIRE((!out.built && out.identityReads == 0 && out.detail == "adapter_attribute_offset"));
    }
    {
        // A stale identity and a bad fixed-state register: the stale identity.
        auto memory = memoryFor(form);
        put(memory.At(kG, false), shadowOf(0x2101), 5);
        const auto out = buildDirect(form, parts, memory, [](CorpusVertexIdentity& identity)
                                     {
                                         identity.vertexCode[20] ^= 1;
                                     });
        UNSCOPED_INFO("the identity comes before the fixed state: " + out.detail);
        REQUIRE((!out.built && out.detail == "scene_mesh_corpus_identity_stale"));
        auto other = memoryFor(form);
        put(other.At(kG, false), shadowOf(0x2101), 5);
        const auto fixed = buildDirect(form, parts, other);
        UNSCOPED_INFO("the fixed state is named: " + fixed.detail);
        REQUIRE((!fixed.built && startsWith(fixed.detail, "scene_mesh_fixed_state 0x2101")));
    }
    {
        // Another declaration format, and a viewport shadow that disagrees: the catalog names the
        // patched VS before it decodes the viewport.
        auto changed                    = form;
        changed.elements[1].type        = kShort2;
        const auto        changedParts  = partsFor(changed);
        auto              memory        = memoryFor(changed);
        const auto        layout        = callFamily(changed, changedParts.pack, memory);
        const std::string layoutRefusal = "scene_mesh_patched_vs_identity";
        UNSCOPED_INFO("another layout is refused under the family's name: " + layout.detail);
        REQUIRE((layout.result == NativeDrawFamilyResult::Refused && layout.detail == layoutRefusal));
        auto other = memoryFor(changed);
        put(other.At(kG, false), 0x3168, 0x12345678);
        const auto both = callFamily(changed, changedParts.pack, other);
        UNSCOPED_INFO("the first-met refusal is named: " + both.detail);
        REQUIRE((both.result == NativeDrawFamilyResult::Refused && both.detail == layoutRefusal));
        // The same before a bad fixed-state register and a wrong color-1 format.
        auto fixed = memoryFor(changed);
        put(fixed.At(kG, false), shadowOf(0x2101), 5);
        put(fixed.At(kG, false), 0x3168, 0x12345678);
        const auto several = callFamily(changed, changedParts.pack, fixed);
        UNSCOPED_INFO("the patched VS comes before the fixed state and the viewport: " + several.detail);
        REQUIRE((several.result == NativeDrawFamilyResult::Refused && several.detail == layoutRefusal));
    }
    {
        // A short swizzle table, a bad declaration offset and a changed format: the patch's input extent.
        auto memory = memoryFor(form);
        put(memory.At(kDeclaration, false), 52 + 12, form.elements[1].offset + 2);
        const auto out = buildDirect(form, parts, memory, {}, [](IndexedBufferDrawInputs& inputs)
                                     {
                                         inputs.swizzleTable.resize(8);
                                     });
        UNSCOPED_INFO("the input extent comes before the offset: " + out.detail);
        REQUIRE((!out.built && out.identityReads == 0 && out.detail == "adapter_patch_input_extent"));
    }
}

// A declaration offset the catalog's patch refuses is refused exactly, not after the resolver's rounding.
void exactOffsets(const Form& form)
{
    const auto parts  = partsFor(form);
    auto       memory = memoryFor(form);
    put(memory.At(kDeclaration, false), 52 + 12, form.elements[1].offset + 2);
    const auto out = callFamily(form, parts.pack, memory);
    UNSCOPED_INFO(form.family + " refuses a declaration offset the layout does not pin");
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == "adapter_attribute_offset"));
}

void unlistedPair(const Form& form)
{
    const auto parts  = partsFor(form, { .pair = false });
    auto       memory = memoryFor(form);
    const auto out    = callFamily(form, parts.pack, memory);
    UNSCOPED_INFO("a pair the family does not list is refused");
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == "scene_mesh_corpus_pair_unlisted"));
}

// The pixel stage's exported targets and the pack's alpha functions.
void outputs()
{
    // A mesh whose pixel stage does not export both bound targets fails admission, and the draw refuses.
    const auto  mesh      = meshForm();
    const auto  meshAlone = partsFor(mesh, { .colorTargets = "[0]" });
    std::string summary, error;
    UNSCOPED_INFO("a prepass PS that exports only RT0 is not admitted: " + error);
    REQUIRE((!AdmitSceneMeshCorpusFamily(*meshAlone.pack, digestOf(mesh), summary, error) && error == "mesh_family_color_targets: ps-main"));
    auto       memory = memoryFor(mesh);
    const auto out    = callFamily(mesh, meshAlone.pack, memory);
    UNSCOPED_INFO("a prepass PS that exports only RT0 is refused at the draw: " + out.detail);
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == "scene_mesh_color_targets"));
    // The second target's format is the guest's RB_COLOR1_INFO; another format is refused with the fixed state.
    auto  other = memoryFor(mesh);
    auto& state = other.At(kG, false);
    put(state, shadowOf(0x2003), (word(state, shadowOf(0x2003)) & ~0xF0000U));
    const auto format = callFamily(mesh, partsFor(mesh).pack, other);
    UNSCOPED_INFO("RB_COLOR1_INFO with another format is refused: " + format.detail);
    REQUIRE((format.result == NativeDrawFamilyResult::Refused && startsWith(format.detail, "scene_mesh_fixed_state 0x2003")));

    // Exports past the two bound targets are discarded; a mesh needs RT0 and RT1 both.
    const auto meshMore = partsFor(mesh, { .colorTargets = "[0, 1, 2, 3]" });
    UNSCOPED_INFO("a mesh PS that exports four targets is admitted: " + error);
    REQUIRE(AdmitSceneMeshCorpusFamily(*meshMore.pack, digestOf(mesh), summary, error));
    auto       meshMoreMemory = memoryFor(mesh);
    const auto meshMoreOut    = callFamily(mesh, meshMore.pack, meshMoreMemory);
    UNSCOPED_INFO("a mesh PS that exports four targets is drawn: " + meshMoreOut.detail);
    REQUIRE((meshMoreOut.result == NativeDrawFamilyResult::Built && meshMoreOut.detail.empty() && meshMoreOut.recipe.extraTargetCount == 1));
    const auto meshSkew = partsFor(mesh, { .colorTargets = "[1, 2, 3]" });
    UNSCOPED_INFO("a mesh PS that exports no RT0 is not admitted");
    REQUIRE((!AdmitSceneMeshCorpusFamily(*meshSkew.pack, digestOf(mesh), summary, error) && error == "mesh_family_color_targets: ps-main"));

    // The menu binds RT0 under an alpha test of Greater; other exports are discarded.
    const auto menu = menuForm();
    for (const char* exports : { "[0, 1]", "[0, 1, 2, 3]" })
    {
        const auto extra = partsFor(menu, { .colorTargets = exports });
        UNSCOPED_INFO(std::string("a menu PS that also exports ") + exports + " is admitted: " + error);
        REQUIRE(AdmitSceneMenuCorpusFamily(*extra.pack, digestOf(menu), summary, error));
        auto       menuMemory = memoryFor(menu);
        const auto menuOut    = callFamily(menu, extra.pack, menuMemory);
        UNSCOPED_INFO(std::string("a menu PS that also exports ") + exports + " is drawn: " + menuOut.detail);
        REQUIRE((menuOut.result == NativeDrawFamilyResult::Built && menuOut.detail.empty() && menuOut.recipe.extraTargetCount == 0));
    }
    const auto menuSkew = partsFor(menu, { .colorTargets = "[1]" });
    UNSCOPED_INFO("a menu PS that exports no RT0 is not admitted");
    REQUIRE((!AdmitSceneMenuCorpusFamily(*menuSkew.pack, digestOf(menu), summary, error) && error == "menu_family_color_targets: ps-main"));
    auto       menuSkewMemory = memoryFor(menu);
    const auto menuSkewOut    = callFamily(menu, menuSkew.pack, menuSkewMemory);
    UNSCOPED_INFO("a menu PS that exports no RT0 is refused at the draw: " + menuSkewOut.detail);
    REQUIRE((menuSkewOut.result == NativeDrawFamilyResult::Refused && menuSkewOut.detail == "scene_mesh_color_targets"));
    const auto lessOnly = partsFor(menu, { .alphaFunctions = "[6]" });
    UNSCOPED_INFO("a menu PS without the Greater alpha test is not admitted");
    REQUIRE((!AdmitSceneMenuCorpusFamily(*lessOnly.pack, digestOf(menu), summary, error) && error == "menu_family_alpha_function: ps-main"));
    auto       lessMemory = memoryFor(menu);
    const auto lessOut    = callFamily(menu, lessOnly.pack, lessMemory);
    UNSCOPED_INFO("and the draw is refused by the common guard: " + lessOut.detail);
    REQUIRE((lessOut.result == NativeDrawFamilyResult::Refused && lessOut.detail == "scene_mesh_recipe_rejected: alpha_function_unsupported"));
}

// The bound texture's descriptor words reach the zero-bias guard.
void biasGuard()
{
    const auto form     = menuForm();
    const auto parts    = partsFor(form, { .zeroBias = true });
    auto       unbiased = memoryFor(form);
    {
        const auto out = callFamily(form, parts.pack, unbiased);
        UNSCOPED_INFO("a zero-bias stage builds with an unbiased descriptor");
        REQUIRE(out.result == NativeDrawFamilyResult::Built);
    }
    // The form binds texture slot 0 alone, so the descriptor words that reach the guard are at 0x4800 + 6 * 0.
    auto biased = memoryFor(form);
    put(biased.At(kG, false), 0x480 + 4 * 4, form.fetch[4] | (3U << 12));
    const auto out = callFamily(form, parts.pack, biased);
    UNSCOPED_INFO("a zero-bias stage refuses the biased descriptor the draw bound: " + out.detail);
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && (out.detail == "scene_mesh_recipe_rejected: descriptor_lod_bias_nonzero")));
}

// The memory-export guard applies to both stages of both forms.
void memoryExport()
{
    for (auto form : { meshForm(), menuForm() })
        for (const bool vertex : { true, false })
        {
            form.memexportVs  = vertex;
            form.memexportPs  = !vertex;
            const auto parts  = partsFor(form);
            auto       memory = memoryFor(form);
            const auto out    = callFamily(form, parts.pack, memory);
            UNSCOPED_INFO(form.family + (vertex ? " VS" : " PS") + " with a memory export is refused");
            REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail.find("memory export") != std::string::npos));
        }
}

void literalShape()
{
    const auto form  = menuForm();
    const auto parts = partsFor(form);
    {
        // A record of another first float4 is not the one the form loads.
        auto memory = memoryFor(form);
        put(memory.At(kVs + 0x200 + 872, false), 20, (251U << 16) | 16U);
        const auto out = callFamily(form, parts.pack, memory);
        UNSCOPED_INFO("another literal shape is refused: " + out.detail);
        REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == "scene_mesh_literal_shape"));
    }
    {
        // A literal value the pack's stage does not hold is not served.
        auto memory = memoryFor(form);
        put(memory.At(kVsResource + kLiteralOffset, true), 4 * 7, 0x12345678);
        const auto out = callFamily(form, parts.pack, memory);
        UNSCOPED_INFO("another literal value is not served: " + out.detail);
        REQUIRE((out.result == NativeDrawFamilyResult::Refused && !out.detail.empty()));
    }
}

void admission()
{
    std::string summary, error;
    for (const auto& form : { meshForm(), menuForm() })
    {
        const auto  parts  = partsFor(form);
        const auto  digest = digestOf(form);
        const auto  prefix = digest.substr(0, 16);
        const auto& name   = form.family;
        const auto  admit  = [&](const NativeCorpusPack& pack, std::string_view asked)
        {
            return form.menu ? AdmitSceneMenuCorpusFamily(pack, asked, summary, error) : AdmitSceneMeshCorpusFamily(pack, asked, summary, error);
        };
        UNSCOPED_INFO(name + " admits its own form: " + error);
        REQUIRE((admit(*parts.pack, digest) && summary == "(1 forms, 1 pairs)"));
        const auto wrong = partsFor(form, { .contract = name + ".corpus.v0" });
        UNSCOPED_INFO(name + " refuses another contract: " + error);
        REQUIRE((!admit(*wrong.pack, digest) && error == name + "_family_contract: " + name + ".corpus.v0"));
        const auto foreign = partsFor(form.menu ? meshForm() : menuForm());
        UNSCOPED_INFO(name + " refuses a pack without its manifest: " + error);
        REQUIRE((!admit(*foreign.pack, digest) && error == name + "_family_missing"));
        const auto unpaired = partsFor(form, { .pair = false });
        UNSCOPED_INFO(name + " refuses a family without the pair: " + error);
        REQUIRE((!admit(*unpaired.pack, digest) && error == name + "_family_pairs: " + prefix));
        // A pair whose vertex stage cannot serve the form fails admission, not the draw.
        for (const auto& [what, options] : { std::pair<const char*, PackOptions>{ "a mini fetch", { .miniFetch = true } }, { "a predicated fetch", { .predicatedFetch = true } } })
        {
            const auto bad = partsFor(form, options);
            UNSCOPED_INFO(name + " refuses a pair with " + what + ": " + error);
            REQUIRE((!admit(*bad.pack, digest) && error == name + "_family_pairs: " + prefix));
        }
        const auto shared = partsFor(form, { .sharedDestination = true });
        UNSCOPED_INFO(name + " admits plain fetches into one register: " + error);
        REQUIRE(admit(*shared.pack, digest));
        const std::string absent = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        UNSCOPED_INFO(name + " refuses a pixel stage the pack lacks: " + error);
        REQUIRE((!admit(*parts.pack, absent) && error == name + "_family_pixel: 0123456789abcdef"));

        // The registered admission pins the real pixel words.
        const auto registration = form.menu ? SceneMenuDrawFamily() : SceneMeshDrawFamily();
        REQUIRE(registration.admitPack);
        NativeDrawFamily  family;
        FakeMemory        memory;
        const std::string real = std::string((form.menu ? kSceneMenuPixelWordDigest : kSceneMeshPixelWordDigest).substr(0, 16));
        UNSCOPED_INFO(name + " registration refuses a pack that lacks its real stages: " + error);
        REQUIRE((!registration.admitPack(parts.pack, readerFor(memory), family, summary, error) && error == name + "_family_pixel: " + real && !family));
    }
    // The menu form samples texture 0: a stage with no texture is not admitted for it.
    const auto menu      = menuForm();
    auto       flat      = menu;
    flat.textures        = 0;
    const auto noTexture = partsFor(flat);
    UNSCOPED_INFO("a menu PS that samples no texture is not admitted: " + error);
    REQUIRE((!AdmitSceneMenuCorpusFamily(*noTexture.pack, digestOf(flat), summary, error) && error == "menu_family_texture_slot: ps-main"));
    // The mesh form samples nothing: a pair with a textured pixel stage is not admitted for it.
    auto textured      = meshForm();
    textured.textures  = 1;
    textured.fetch     = textureFetch();
    const auto sampled = partsFor(textured);
    UNSCOPED_INFO("a mesh PS that samples a texture is not admitted: " + error);
    REQUIRE((!AdmitSceneMeshCorpusFamily(*sampled.pack, digestOf(textured), summary, error) && error == "mesh_family_texture_slot: ps-main"));
}

// The same form with two interpolator inputs: its VS and PS metadata carry them.
Form withInputs(Form form)
{
    form.psInputs = 2;
    return form;
}

// The pixel interface words, the VS linkage lists and the menu's raw literal
// table are read on the corpus route alone.
void reads()
{
    for (const auto& form : { withInputs(meshForm()), withInputs(menuForm()) })
        for (const bool corpus : { false, true })
        {
            auto              memory = memoryFor(form);
            const auto        inputs = readInputs(form, memory, corpus);
            const std::size_t base = 36 + form.elements.size() * 4, vertexSize = corpus ? base + 2 * 4 + 4 : base;
            UNSCOPED_INFO(form.family + (corpus ? " corpus" : " catalog") + " read extents");
            REQUIRE((inputs.pixelMetadata.size() == (corpus ? 40U : 32U) && inputs.vertexMetadata.size() == vertexSize));
            if (corpus)
                REQUIRE((word(Bytes(inputs.pixelMetadata.begin(), inputs.pixelMetadata.end()), 32) == 0x11110000));
            // The menu's table is captured in the same pass as its code, for the corpus route.
            UNSCOPED_INFO(form.family + (corpus ? " corpus" : " catalog") + " literal table capture");
            REQUIRE(inputs.vertexLiterals.size() == (form.menu && corpus ? 40U : 0U));
        }
    // A pixel metadata object that ends at its header is still read by the catalog route
    // and refused by the corpus route.
    for (const auto& base : { withInputs(meshForm()), withInputs(menuForm()) })
        for (const bool corpus : { false, true })
        {
            auto memory = memoryFor(base);
            memory.At(kPs + 0x100 + 40, false).resize(32);
            IndexedBufferDrawInputs                       inputs;
            std::string                                   error;
            const std::string                             digest = digestOf(base);
            const std::array<IndexedBufferPixelShader, 1> shaders{ { { digest, 0 } } };
            const bool                                    read = ReadIndexedBufferDrawInputs(submissionFor(base), readerFor(memory), shaders, inputs, error, base.menu ? IndexedBufferForm::Menu : IndexedBufferForm::Prepass, {}, {}, corpus) && inputs.inputsComplete;
            UNSCOPED_INFO(base.family + (corpus ? " corpus" : " catalog") + " read of a short pixel metadata object: " + error);
            REQUIRE((corpus ? (!read && error == "indexed_buffer_pixel_metadata_extent") : (read && inputs.pixelMetadata.size() == 32)));
        }
}

// A form with two interpolator inputs resolves and builds through its family.
void buildsWithInputs(const Form& form)
{
    builds(withInputs(form));
}

// The linkage data of an unlinked draw is part of what the identity must still match.
void staleLinkage(const Form& base)
{
    const auto form   = withInputs(base);
    const auto parts  = partsFor(form);
    const auto at     = 36 + form.elements.size() * 4;
    auto       memory = memoryFor(form);
    const auto fresh  = buildDirect(form, parts, memory);
    UNSCOPED_INFO("the unchanged linkage builds: " + fresh.detail);
    REQUIRE(fresh.built);
    for (const auto& [name, offset, mask] : { std::tuple<const char*, std::size_t, std::uint8_t>{ "an interpolator word", at + 3, 0x02 }, { "its list", at + 2 * 4 + 3, 0x01 } })
    {
        auto       held = memoryFor(form);
        const auto out  = buildDirect(form, parts, held, [&](CorpusVertexIdentity& identity)
                                      {
                                         identity.vertexMetadata[offset] ^= mask;
                                      });
        UNSCOPED_INFO(std::string("a changed ") + name + " is stale: " + out.detail);
        REQUIRE((!out.built && out.detail == "scene_mesh_corpus_identity_stale"));
    }
}

// An input that is no candidate has neither a route nor a refusal.
void foreign()
{
    const auto                       form  = meshForm();
    const auto                       parts = partsFor(form);
    DirectBuild                      result;
    const NativeCorpusIdentitySource source = [&](CorpusVertexIdentity&, std::string&)
    {
        ++result.identityReads;
        return false;
    };
    const IndexedBufferDrawInputs inputs;
    UNSCOPED_INFO("a non-candidate is not mine");
    REQUIRE((!BuildSceneMeshCorpusDraw(inputs, source, *parts.pack, parts.family, result.recipe, result.detail) && result.detail.empty() && result.identityReads == 0));
    REQUIRE((!BuildSceneMenuCorpusDraw(inputs, source, *parts.pack, parts.family, result.recipe, result.detail) && result.detail.empty() && result.identityReads == 0));
    UNSCOPED_INFO("a pack without the family cannot make it");
    FakeMemory memory;
    REQUIRE_THROWS(MakeSceneMenuCorpusDrawFamily(readerFor(memory), parts.pack));
}

void withPacks(const std::function<void()>& body)
{
    std::vector<std::filesystem::path> made;
    {
        PackRoots roots;
        gRoots = &roots;

        struct Reset
        {
            ~Reset()
            {
                gRoots = nullptr;
            }
        } reset;

        body();
        made = roots.roots;
    }
    UNSCOPED_INFO("the temporary pack directories are removed");
    REQUIRE(!made.empty());
    for (const auto& root : made)
        REQUIRE(!std::filesystem::exists(root));
}

} // namespace

TEST_CASE("corpus_mesh_menu_mesh", "[ctest][corpus-mesh-menu][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  const auto form = meshForm();
                  builds(form);
                  staleIdentity(form);
                  errorOrder(form);
                  exactOffsets(form);
                  unlistedPair(form);
                  buildsWithInputs(form);
                  staleLinkage(form);
              });
}

TEST_CASE("corpus_mesh_menu_menu", "[ctest][corpus-mesh-menu][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  const auto form = menuForm();
                  builds(form);
                  builds(menuForm(true));
                  staleIdentity(form);
                  errorOrder(form);
                  exactOffsets(form);
                  unlistedPair(form);
                  biasGuard();
                  literalShape();
                  buildsWithInputs(form);
                  staleLinkage(form);
              });
}

TEST_CASE("corpus_mesh_menu_outputs_and_guards", "[ctest][corpus-mesh-menu][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  outputs();
                  memoryExport();
                  foreign();
              });
}

TEST_CASE("corpus_mesh_menu_admission", "[ctest][corpus-mesh-menu][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks(admission);
}

TEST_CASE("corpus_mesh_menu_reads", "[ctest][corpus-mesh-menu][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    reads();
}
