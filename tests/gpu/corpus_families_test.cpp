// The solid panel, label and GFx families served from a corpus pack. Every
// shader word, vertex and texel here is synthetic: the families' real pixel
// words are pinned by digest, so each test names the digest of its own words
// and the registered admissions are checked only against the real digests.
#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/d3d12/native_texture_upload.h"
#include "gpu/guest_d3d/gfx_draw_adapter.h"
#include "gpu/guest_d3d/label_draw_adapter.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/solid_draw_adapter.h"
#include "gpu/guest_d3d/ui_draw_fast.h"
#include "logging_scope.hpp"
#include "native_corpus_fixture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

using Bytes = std::vector<std::uint8_t>;

void put(Bytes& bytes, std::size_t offset, std::uint32_t value)
{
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
    unsigned            reads = 0;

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
        ++reads;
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

// The shadow offset of a hardware register, as FillGuestDrawRegisters copies them.
std::uint32_t shadowOf(std::uint32_t reg)
{
    for (const auto& [from, to, count] : { std::array<std::uint32_t, 3>{ 0x2880, 0x2000, 16 }, { 0x28C0, 0x2080, 3 }, { 0x28CC, 0x2100, 21 }, { 0x2920, 0x2180, 5 }, { 0x2934, 0x2200, 12 }, { 0x29B8, 0x2300, 38 } })
        if (reg >= to && reg < to + count)
            return from + (reg - to) * 4;
    throw std::runtime_error("register has no shadow");
}

constexpr std::uint32_t kG = 0x50000000, kVs = 0x40010000, kPs = 0x40020000, kDeclaration = 0x40030000, kStack = 0x70000000;
constexpr std::uint32_t kVsResource = 0x00100000, kPsResource = 0x00200000;
constexpr std::uint32_t kVertices = 0x70200000, kIndices = 0x70300000;
// Declaration types: k_32_32_32_32_FLOAT, k_32_32_FLOAT, k_16_16 signed integer, k_8_8_8_8 normalized.
constexpr std::uint32_t kFloat4 = 0x001A23A6, kFloat2 = 0x002C23A5, kShort2 = 0x002C2319, kBytes = 0x001A2086;
// An identity swizzle for every fetch template.
constexpr std::uint32_t kXyzw = 0x688;

// A texture fetch descriptor from its fields, chosen here: the type, clamps,
// pitch and tiling of dword 0, the format, endianness and base address of
// dword 1, the size, the channel swizzle with linear mag and min filters, and a
// two-dimensional dimension. The bias dword is clear.
std::array<std::uint32_t, 6> descriptor(std::uint32_t format, std::uint32_t endian, bool tiled, std::uint32_t clamp, std::uint32_t base, std::uint32_t width, std::uint32_t height, std::array<std::uint32_t, 4> swizzle)
{
    const std::uint32_t pitch = width / 32;
    return { 2U | clamp << 10 | clamp << 13 | pitch << 22 | (tiled ? 1U << 31 : 0U),
             format | endian << 6 | base << 12,
             (width - 1) | (height - 1) << 13,
             swizzle[0] << 1 | swizzle[1] << 4 | swizzle[2] << 7 | swizzle[3] << 10 | 1U << 19 | 1U << 21,
             0,
             1U << 9 };
}

// A linear k_8 label texture, and tiled k_8_8_8_8 GFx textures at distinct addresses and sizes.
const std::array<std::uint32_t, 6> kLabelFetch  = descriptor(2, 0, false, 0, 0x00081, 256, 64, { 4, 4, 4, 0 });
const std::array<std::uint32_t, 6> kGfxFetch    = descriptor(6, 2, true, 2, 0x000B3, 256, 64, { 2, 1, 0, 3 });
const std::array<std::uint32_t, 6> kGfxFetchTwo = descriptor(6, 2, true, 2, 0x000D7, 128, 128, { 2, 1, 0, 3 });

struct Element
{
    std::uint32_t offset = 0, type = 0, usage = 0, index = 0;
};

// One draw form: the call it comes through, its vertex layout and the words
// and metadata of its shader pair.
struct Form
{
    std::string                  family;
    NativeDrawHook               hook   = NativeDrawHook::IndexedUp;
    std::uint32_t                caller = 0, stride = 0, vertexCount = 4, indexCount = 6;
    std::vector<Element>         elements;
    std::size_t                  vsBytes = 0, psBytes = 0;
    std::uint32_t                program = 0, context = 0, interpolators = 0;
    std::uint32_t                textures = 0;
    std::array<std::uint32_t, 6> fetch{};
    std::uint32_t                psSeed = 0;
    std::array<std::uint32_t, 6> secondFetch{};
    // Interpolator inputs of the pixel metadata, the same count on the VS so no linkage runs.
    std::uint32_t psInputs = 0;
};

Form panelForm()
{
    Form form;
    form.family   = "panel";
    form.caller   = 0x82303E40;
    form.stride   = 8;
    form.elements = { { 0, kShort2, 0, 0 }, { 4, kBytes, 1, 0 } };
    form.vsBytes  = 132;
    form.psBytes  = 36;
    form.program  = 0x20300D05;
    form.context  = 4;
    form.psSeed   = 0xA0000000;
    return form;
}

Form labelForm()
{
    Form form;
    form.family      = "label";
    form.hook        = NativeDrawHook::NonindexedUp;
    form.caller      = kLabelDrawCaller;
    form.stride      = kLabelStride;
    form.vertexCount = 6;
    form.indexCount  = 0;
    form.elements    = { { 0, kFloat4, 0, 0 }, { 16, kFloat2, 5, 0 }, { 24, kBytes, 1, 0 } };
    form.vsBytes     = 60;
    form.psBytes     = 24;
    // The label catalog pins the program words of its fixed state.
    const auto fixed = [](std::uint32_t reg)
    {
        return std::ranges::find(kLabelFixedState, reg, &std::pair<std::uint32_t, std::uint32_t>::first)->second;
    };
    form.program       = fixed(0x2180);
    form.context       = fixed(0x2181);
    form.interpolators = fixed(0x2182);
    form.textures      = 1;
    form.fetch         = kLabelFetch;
    form.psSeed        = 0xB0000000;
    return form;
}

// The GFx forms in the catalog's order: loading (stride 12, one texture), stride 4
// with one texture, stencil (stride 4, none), stride 12 with none, and stride 12
// with two textures. Each has pixel words of its own.
Form gfxFormAt(std::size_t index)
{
    struct Shape
    {
        std::uint32_t stride, textures, seed;
    };

    constexpr std::array<Shape, 5> shapes{ { { 12, 1, 0xC0000000 }, { 4, 1, 0xE0000000 }, { 4, 0, 0xD0000000 }, { 12, 0, 0xF0000000 }, { 12, 2, 0xE8000000 } } };
    const auto                     shape = shapes[index];
    Form                           form;
    form.family   = "gfx";
    form.caller   = kGfxDrawCaller;
    form.stride   = shape.stride;
    form.elements = { { 0, kShort2, 0, 0 } };
    for (std::uint32_t offset = 4; offset < shape.stride; offset += 4)
        form.elements.push_back({ offset, kBytes, 1, (offset - 4) / 4 });
    form.vsBytes  = 12 * (form.elements.size() + 2);
    form.psBytes  = 24;
    form.program  = 0x20300D05;
    form.context  = 4;
    form.textures = shape.textures;
    form.fetch    = shape.textures ? kGfxFetch : std::array<std::uint32_t, 6>{};
    if (shape.textures > 1)
        form.secondFetch = kGfxFetchTwo;
    form.psSeed = shape.seed;
    return form;
}

Form gfxForm()
{
    return gfxFormAt(0);
}

// The stencil-style form: stride 4, no texture.
Form gfxPlainForm()
{
    return gfxFormAt(2);
}

Bytes vsCode(const Form& form)
{
    Bytes         code(form.vsBytes);
    const auto    fetches  = std::uint32_t(form.elements.size());
    std::uint32_t sequence = 0;
    for (std::uint32_t i = 0; i < fetches; ++i)
        sequence |= 1U << (i * 2);
    // With interpolators, one more ALU instruction in the clause: the export the linkage lists name.
    const auto count = fetches + (form.psInputs ? 1 : 0);
    put(code, 0, 1 | count << 12 | sequence << 16);
    put(code, 4, 0x1000);
    if (form.psInputs)
        put(code, (fetches + 1) * 12, 1U << 15);
    return code;
}

Bytes psCode(const Form& form)
{
    Bytes code(form.psBytes);
    for (std::size_t i = 0; i < code.size(); i += 4)
        put(code, i, form.psSeed + std::uint32_t(i));
    return code;
}

// Vertex v's fixture values: distinct per vertex, element and component.
std::int16_t shortValue(std::uint32_t v, std::uint32_t element, std::uint32_t component)
{
    return static_cast<std::int16_t>((component ? -1 : 1) * std::int32_t(100 + v * 7 + element * 31 + component * 53));
}

std::uint32_t colorWord(std::uint32_t v, std::uint32_t element)
{
    const std::uint32_t base = 0x10 + v * 3 + element * 0x40;
    return (base + 0) << 24 | (base + 1) << 16 | (base + 2) << 8 | (base + 3);
}

float floatValue(std::uint32_t v, std::uint32_t element, std::uint32_t component)
{
    return float(v * 4 + element * 16 + component) * 0.25F + 1.0F;
}

// The words of a texture's bytes: distinct per slot.
Bytes textureBytes(const std::array<std::uint32_t, 6>& fetch, std::uint32_t slot)
{
    NativeTextureMemoryRange range;
    std::string              error;
    UNSCOPED_INFO("synthetic texture range: " + error);
    REQUIRE(GetNativeTextureMemoryRange(fetch, range, error));
    Bytes bytes(range.size);
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<std::uint8_t>(i * (7 + slot * 4) + 3 + slot * 50);
    return bytes;
}

std::uint32_t textureAddress(const std::array<std::uint32_t, 6>& fetch)
{
    NativeTextureMemoryRange range;
    std::string              error;
    REQUIRE(GetNativeTextureMemoryRange(fetch, range, error));
    return range.address;
}

// The fixed state every form shares, over a device shadow whose viewport words
// follow the registers as the guest keeps them.
void setViewport(Bytes& state, std::uint32_t width, std::uint32_t height);

void applyState(Bytes& state, const Form& form)
{
    for (const auto& [reg, value] : kGfxFixedState)
        put(state, shadowOf(reg), value);
    if (form.family == "label")
        for (const auto& [reg, value] : kLabelFixedState)
            put(state, shadowOf(reg), value);
    put(state, shadowOf(0x2200), 0x24F00770);
    put(state, shadowOf(0x2201), 0x07060706);
    put(state, shadowOf(0x2202), 0x87000004);
    put(state, shadowOf(0x2104), 15);
    setViewport(state, 1280, 720);
}

// The window scissor and viewport of a target that starts at the origin, and
// the viewport words the guest keeps beside them.
void setViewport(Bytes& state, std::uint32_t width, std::uint32_t height)
{
    put(state, shadowOf(0x2082), (height << 16) | width);
    put(state, shadowOf(0x210F), std::bit_cast<std::uint32_t>(float(width) / 2));
    put(state, shadowOf(0x2110), std::bit_cast<std::uint32_t>(float(width) / 2));
    put(state, shadowOf(0x2111), std::bit_cast<std::uint32_t>(-float(height) / 2));
    put(state, shadowOf(0x2112), std::bit_cast<std::uint32_t>(float(height) / 2));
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

    // VS object: header to 912, metadata at +0x100 + 872, no literal table. The
    // fetch templates write r1..rN with an identity swizzle, in the code and in
    // the object, as a corpus draw's fetches may not write r0.
    Bytes vsHeader(912);
    put(vsHeader, 32, kVsResource);
    put(vsHeader, 896, 0x100);
    // Each interpolator names the one list, which holds only its terminator.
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
        {
            const auto at   = v * form.stride + form.elements[e].offset;
            const auto type = form.elements[e].type;
            if (type == kShort2)
                put(vertices, at, (std::uint32_t(std::uint16_t(shortValue(v, e, 1))) << 16) | std::uint16_t(shortValue(v, e, 0)));
            else if (type == kBytes)
                put(vertices, at, colorWord(v, e));
            else
                for (std::uint32_t c = 0; c < (type == kFloat4 ? 4U : 2U); ++c)
                    put(vertices, at + c * 4, std::bit_cast<std::uint32_t>(floatValue(v, e, c)));
        }
    memory.Add(kVertices, false, vertices);
    if (form.indexCount)
    {
        Bytes indices;
        for (const std::uint16_t index : { 0, 1, 2, 2, 1, 3 })
            indices.insert(indices.end(), { std::uint8_t(index >> 8), std::uint8_t(index) });
        memory.Add(kIndices, false, indices);
    }
    Bytes stride(4);
    put(stride, 0, form.stride);
    memory.Add(kStack + 84, false, stride);

    Bytes state(0x3500);
    put(state, 0x3194, kPs);
    put(state, 0x3198, kVs);
    put(state, 0x2E2C, kDeclaration);
    for (std::uint32_t slot = 0; slot < form.textures; ++slot)
    {
        const auto& fetch = slot ? form.secondFetch : form.fetch;
        for (std::size_t i = 0; i < 6; ++i)
            put(state, 0x480 + (slot * 6 + i) * 4, fetch[i]);
        memory.Add(textureAddress(fetch), true, textureBytes(fetch, slot));
    }
    applyState(state, form);
    memory.Add(kG, false, state);
    return memory;
}

NativeDrawSubmission submissionFor(const Form& form)
{
    NativeDrawSubmission submission;
    submission.hook   = form.hook;
    submission.caller = form.caller;
    submission.stack  = kStack;
    if (form.hook == NativeDrawHook::NonindexedUp)
        submission.arguments = { kG, 4, form.vertexCount, kVertices, form.stride, 0, 0, 0 };
    else
        submission.arguments = { kG, 4, 0, form.vertexCount, form.indexCount, kIndices, 1, kVertices };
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
    bool                       zeroBias = false;
    // Whether the family lists the pair.
    bool pair = true;
    // The vertex stage's first fetch is mini or predicated, or every fetch writes one register.
    bool miniFetch = false, predicatedFetch = false, sharedDestination = false;
    // The vertex stage's recorded fetch count when it is not the form's.
    std::optional<std::size_t> fetchSites;
    // The pixel stage's exported color targets.
    std::string colorTargets = "[0]";
    // Every listed slot is declared 1d.
    bool oneD = false;
};

std::string familyContract(const std::string& family)
{
    return family + ".corpus.v1";
}

// A pack of the form's own stages, from the words and metadata its synthetic
// memory holds.
std::filesystem::path writePack(const Form& form, const PackOptions& options = {})
{
    auto       memory   = memoryFor(form);
    const auto vsWords  = memory.At(kVsResource, true);
    const auto psWords  = memory.At(kPsResource, true);
    const auto metadata = memory.At(kVs + 0x100 + 872, false);
    const auto root     = corpus_fixture::freshRoot("corpus-family");
    if (gRoots)
        gRoots->roots.push_back(root);

    std::vector<std::uint32_t> header, records;
    for (std::size_t i = 0; i < 9; ++i)
        header.push_back(word(metadata, i * 4));
    for (std::size_t i = 0; i < header[7]; ++i)
        records.push_back(word(metadata, 36 + i * 4));
    // The VS's interpolator words and their lists, which hold only a terminator.
    std::vector<std::uint32_t> interpolators, inputRegisters;
    std::string                lists;
    for (std::uint32_t i = 0; i < form.psInputs; ++i)
    {
        interpolators.push_back(word(metadata, 36 + records.size() * 4 + i * 4));
        lists += std::string(i ? ", " : "") + "[" + std::to_string(word(metadata, 36 + (records.size() + form.psInputs) * 4)) + "]";
        inputRegisters.push_back((word(memory.At(kPs + 0x100 + 40, false), 32 + i * 4) >> 8) & 15);
    }
    // The inputs a multisampled draw samples at the centroid: every input for
    // sample control 0, or those whose pattern bit is clear for control 2.
    std::vector<std::uint32_t> centroid;
    const auto                 control = (form.context >> 2) & 3;
    for (const auto reg : inputRegisters)
        if (control == 0 || (control == 2 && !((form.interpolators >> (16 + reg)) & 1)))
            centroid.push_back(reg);
    std::string sites;
    for (std::size_t i = 0; i < options.fetchSites.value_or(records.size()); ++i)
        sites += std::string(i ? ", " : "") + "{ slot = " + std::to_string(i + 1) + ", destination_register = " + std::to_string(options.sharedDestination ? 1 : i + 1) +
                 ", mini_fetch = " + (options.miniFetch && !i ? "true" : "false") + ", predicated = " + (options.predicatedFetch && !i ? "true" : "false") + ", predicate_condition = false }";
    std::string registers;
    for (std::size_t i = 0; i < records.size(); ++i)
        registers += std::string(i ? ", " : "") + std::to_string(i + 1);
    const std::string reconstruction = "[reconstruction]\nheader = " + corpus_fixture::list(header) + "\nfield_words = []\nfetch_records = " + corpus_fixture::list(records) +
                                       "\ninterpolators = " + corpus_fixture::list(interpolators) + "\nlinkage_lists = [" + lists + "]\n[reconstruction.definitions]\npresent = false\nheader = [0, 0, 0, 0]\ntrailing_words = []\nfloats = []\nint4 = []\n";

    const auto                 vsCodeDigest = corpus_fixture::putObject(root, vsWords, ".ucode.be.bin");
    const auto                 psCodeDigest = corpus_fixture::putObject(root, psWords, ".ucode.be.bin");
    const auto                 vsBody       = corpus_fixture::putObject(root, corpus_fixture::textBytes("FVS0"), ".dxil");
    const auto                 psBody       = corpus_fixture::putObject(root, corpus_fixture::textBytes("FPS0"), ".dxil");
    const std::string          identity     = "schema_version = 1\ncontainer_sha256 = \"" + std::string(64, '1') + "\"\ntranslation_sha256 = \"" + std::string(64, '2') + "\"\n";
    std::string                textures, bindings;
    const auto                 slots  = options.pixelSlots.empty() ? std::vector<std::uint32_t>(form.textures) : options.pixelSlots;
    std::vector<std::uint32_t> listed = slots;
    if (options.pixelSlots.empty())
        for (std::uint32_t i = 0; i < listed.size(); ++i)
            listed[i] = i;
    const std::string dimension = options.oneD ? "1d" : "2d";
    for (std::size_t i = 0; i < listed.size(); ++i)
    {
        textures += std::string(i ? ", " : "") + "{ slot = " + std::to_string(listed[i]) + ", dimension = \"" + dimension + "\" }";
        bindings += std::string(i ? ", " : "") + "{ slot = " + std::to_string(listed[i]) + ", descriptor_index = " + std::to_string(i) + ", dimension = \"" + dimension + "\" }";
    }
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
                                  "\ninputs = " + corpus_fixture::list(inputRegisters) + "\ncolor_targets = " + options.colorTargets + "\ndepth = false\nalpha_test_applicable = true\nsupported_alpha_functions = [4, 6]\n");
    corpus_fixture::writeText(root / form.family / "family.toml",
                              "schema_version = 1\nfamily = \"" + form.family + "\"\ncontract = \"" + (options.contract.empty() ? familyContract(form.family) : options.contract) +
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

// The form's pixel digest, which its reader recognizes in place of the
// retail words' digest.
std::string digestOf(const Form& form)
{
    return IndexedBufferMicrocodeWordDigest(psCode(form));
}

std::shared_ptr<const GfxDrawCatalog> gfxFormsOf(const Form&)
{
    // The loading form first, as the production catalog lists it.
    auto catalog = std::make_shared<GfxDrawCatalog>();
    for (std::size_t i = 0; i < 5; ++i)
    {
        const auto    form = gfxFormAt(i);
        GfxDrawShader entry;
        entry.shader.pixelGuestWordDigest = digestOf(form);
        entry.stride                      = form.stride;
        entry.textures                    = form.textures;
        for (std::uint32_t offset = 0; offset < form.stride; offset += 4)
            entry.attributeOffsets.push_back(offset);
        catalog->entries.push_back(std::move(entry));
    }
    return catalog;
}

NativeDrawFamily familyFor(const Form& form, std::shared_ptr<const NativeCorpusPack> pack, FakeMemory& memory, ReadMemory read)
{
    (void)memory;
    if (form.family == "panel")
        return MakeSolidPanelCorpusDrawFamily(std::move(read), std::move(pack), digestOf(form));
    if (form.family == "label")
        return MakeLabelCorpusDrawFamily(std::move(read), std::move(pack), digestOf(form));
    return MakeGfxCorpusDrawFamily(std::move(read), std::move(pack), gfxFormsOf(form));
}

// What a family call left: its result, the recipe and the detail.
struct Outcome
{
    NativeDrawFamilyResult result = NativeDrawFamilyResult::NotMine;
    NativeDrawReplayRecipe recipe;
    std::string            detail;
};

Outcome callFamily(const Form& form, const std::shared_ptr<const NativeCorpusPack>& pack, FakeMemory& memory)
{
    Outcome    outcome;
    const auto family = familyFor(form, pack, memory, readerFor(memory));
    outcome.result    = family(submissionFor(form), outcome.recipe, outcome.detail);
    UNSCOPED_INFO("family detail: " + outcome.detail);
    return outcome;
}

bool startsWith(const std::string& text, const std::string& prefix)
{
    return text.starts_with(prefix);
}

// Decoded slot `attribute` of vertex `v` in a recipe's vertex data.
std::array<float, 4> slotOf(const NativeDrawReplayRecipe& recipe, std::uint32_t v, std::uint32_t attribute)
{
    std::array<float, 4> slot{};
    std::memcpy(slot.data(), recipe.vertexBytes().data() + std::size_t(v) * recipe.vertexStrideBytes + attribute * 16, sizeof(slot));
    return slot;
}

// Checks every vertex's decoded values against the fixture values that were
// written to its guest bytes.
void requireDecoded(const Form& form, const NativeDrawReplayRecipe& recipe)
{
    UNSCOPED_INFO("the recipe has one slot per attribute");
    REQUIRE((recipe.vertexAttributeCount == form.elements.size() && recipe.vertexStrideBytes == form.elements.size() * 16));
    for (std::uint32_t v = 0; v < form.vertexCount; ++v)
        for (std::uint32_t e = 0; e < form.elements.size(); ++e)
        {
            const auto slot = slotOf(recipe, v, e);
            const auto type = form.elements[e].type;
            INFO("vertex " << v << " attribute " << e << " decoded " << slot[0] << " " << slot[1] << " " << slot[2] << " " << slot[3]);
            if (type == kShort2)
                REQUIRE((slot[0] == float(shortValue(v, e, 0)) && slot[1] == float(shortValue(v, e, 1))));
            else if (type == kBytes)
            {
                const auto color = colorWord(v, e);
                // Normalized bytes: the guest dword is byte-swapped to host order, so x is its low byte.
                const std::array<std::uint32_t, 4> channels{ color & 255, (color >> 8) & 255, (color >> 16) & 255, color >> 24 };
                for (std::uint32_t c = 0; c < 4; ++c)
                    REQUIRE(std::abs(slot[c] - float(channels[c]) / 255.0F) < 1e-6F);
            }
            else
            {
                const std::uint32_t count = type == kFloat4 ? 4 : 2;
                for (std::uint32_t c = 0; c < count; ++c)
                    REQUIRE(slot[c] == floatValue(v, e, c));
            }
        }
}

void requireIndices(const NativeDrawReplayRecipe& recipe)
{
    const std::array<std::uint32_t, 6> expected{ 0, 1, 2, 2, 1, 3 };
    UNSCOPED_INFO("the recipe holds the draw's own indices");
    REQUIRE((recipe.indexSpan().size() == expected.size() && std::ranges::equal(recipe.indexSpan(), expected)));
}

// The bytes the draw's own texture memory holds, decoded as the recipe's.
void requireTexture(const std::array<std::uint32_t, 6>& fetch, std::uint32_t slot, const NativeDrawReplayRecipe& recipe, std::uint32_t bindingSlot)
{
    NativeDrawReplayTexture expected;
    std::string             error;
    UNSCOPED_INFO("the expected texture decodes: " + error);
    REQUIRE(DecodeNativeTexture(fetch, textureBytes(fetch, slot), expected, error));
    const auto& bound = recipe.textures[bindingSlot];
    UNSCOPED_INFO("the bound texture is the decode of this slot's own bytes");
    REQUIRE((bound.width == expected.width && bound.height == expected.height && bound.format == expected.format && std::ranges::equal(bound.payloadBytes(), expected.payloadBytes())));
}

// The form's family manifest and the identity of its own VS.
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

// The solid inputs of the form's draw, as its reader reads them.
template <typename Inputs>
Inputs readInputs(const Form& form, FakeMemory& memory, bool corpus = true);

template <>
SolidDrawInputs readInputs<SolidDrawInputs>(const Form& form, FakeMemory& memory, bool corpus)
{
    SolidDrawInputs          inputs;
    std::string              error;
    const auto               s    = submissionFor(form);
    const auto&              r    = s.arguments;
    const auto               read = readerFor(memory);
    const IndexedUpArguments arguments{ r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], form.stride, s.caller };
    UNSCOPED_INFO("synthetic panel inputs: " + error);
    REQUIRE((ReadSolidDrawInputs(arguments, read, inputs, error, digestOf(form), corpus) && inputs.inputsComplete));
    return inputs;
}

template <>
LabelDrawInputs readInputs<LabelDrawInputs>(const Form& form, FakeMemory& memory, bool corpus)
{
    LabelDrawInputs inputs;
    std::string     error;
    UNSCOPED_INFO("synthetic label inputs: " + error);
    REQUIRE((ReadLabelDrawInputsForDigest(digestOf(form), submissionFor(form), readerFor(memory), inputs, error, corpus) && inputs.inputsComplete));
    return inputs;
}

template <>
GfxDrawInputs readInputs<GfxDrawInputs>(const Form& form, FakeMemory& memory, bool corpus)
{
    GfxDrawInputs inputs;
    std::string   error;
    UNSCOPED_INFO("synthetic GFx inputs: " + error);
    REQUIRE((ReadGfxDrawInputs(submissionFor(form), readerFor(memory), *gfxFormsOf(form), inputs, error, corpus) && inputs.inputsComplete));
    return inputs;
}

CorpusVertexIdentity identityOf(const Form& form, FakeMemory& memory)
{
    CorpusVertexIdentity identity;
    std::string          error;
    UNSCOPED_INFO("the identity reads: " + error);
    REQUIRE(ReadCorpusVertexIdentity(kG, readerFor(memory), identity, error));
    return identity;
}

// Builds `form`'s draw straight from inputs and an identity.
struct DirectBuild
{
    bool                   built = false;
    NativeDrawReplayRecipe recipe;
    std::string            detail;
    unsigned               identityReads = 0;
};

DirectBuild buildDirect(const Form& form, const Parts& parts, FakeMemory& memory, const std::function<void(CorpusVertexIdentity&)>& edit = {}, const std::function<void(SolidDrawInputs&)>& editInputs = {})
{
    DirectBuild                      result;
    const NativeCorpusIdentitySource source = [&](CorpusVertexIdentity& identity, std::string& error)
    {
        ++result.identityReads;
        error.clear();
        identity = identityOf(form, memory);
        if (edit)
            edit(identity);
        return true;
    };
    if (form.family == "panel")
    {
        auto inputs = readInputs<SolidDrawInputs>(form, memory);
        if (editInputs)
            editInputs(inputs);
        result.built = BuildSolidPanelCorpusDraw(inputs, source, *parts.pack, parts.family, result.recipe, result.detail);
    }
    else if (form.family == "label")
    {
        auto inputs = readInputs<LabelDrawInputs>(form, memory);
        if (editInputs)
            editInputs(inputs);
        result.built = BuildLabelCorpusDraw(inputs, source, *parts.pack, parts.family, result.recipe, result.detail);
    }
    else
    {
        auto inputs = readInputs<GfxDrawInputs>(form, memory);
        if (editInputs)
            editInputs(inputs);
        result.built = BuildGfxCorpusDraw(inputs, source, *parts.pack, parts.family, *gfxFormsOf(form), result.recipe, result.detail);
    }
    UNSCOPED_INFO("build detail: " + result.detail);
    return result;
}

// ---------------------------------------------------------------------------

// A form builds through its family from a pack of its own stages, with values
// decoded from its own vertex, index and texture bytes.
void builds(const Form& form, std::uint32_t expectedAttributes)
{
    const auto parts  = partsFor(form);
    auto       memory = memoryFor(form);
    const auto out    = callFamily(form, parts.pack, memory);
    UNSCOPED_INFO(form.family + " builds from the pack");
    REQUIRE((out.result == NativeDrawFamilyResult::Built && out.detail.empty()));
    const auto& recipe = out.recipe;
    REQUIRE(recipe.vertexAttributeCount == expectedAttributes);
    UNSCOPED_INFO("the recipe runs the pack's own stages on the presented target");
    REQUIRE((recipe.vertexShaderHash == NativeCorpusStageHash(*parts.pack->FindStage("vs-main")) && recipe.pixelShaderHash == NativeCorpusStageHash(*parts.pack->FindStage("ps-main")) &&
             recipe.width == 1280 && recipe.height == 720 && recipe.sampleCount == 4));
    requireDecoded(form, recipe);
    if (form.indexCount)
        requireIndices(recipe);
    else
    {
        UNSCOPED_INFO("a nonindexed draw numbers its own vertices");
        REQUIRE(recipe.indexSpan().size() == form.vertexCount);
    }
    UNSCOPED_INFO("the texture mask names the sampled slots");
    REQUIRE(recipe.textureMask == (1U << form.textures) - 1);
    for (std::uint32_t slot = 0; slot < form.textures; ++slot)
        requireTexture(slot ? form.secondFetch : form.fetch, slot, recipe, slot);
}

// The draw's own captured identity must be the fresh one, field by field.
void staleIdentity(const Form& form)
{
    const auto        parts  = partsFor(form);
    auto              memory = memoryFor(form);
    const std::string stale  = form.family + "_corpus_identity_stale";
    {
        const auto fresh = buildDirect(form, parts, memory);
        UNSCOPED_INFO("the fresh identity builds");
        REQUIRE((fresh.built && fresh.identityReads == 1));
    }
    const std::vector<std::pair<const char*, std::function<void(CorpusVertexIdentity&)>>> edits{
        { "microcode", [](CorpusVertexIdentity& identity)
          {
              identity.vertexCode[20] ^= 1;
          } },
        { "fetch records", [](CorpusVertexIdentity& identity)
          {
              identity.fetchRecords[3] ^= 1;
          } },
        { "fetch templates", [](CorpusVertexIdentity& identity)
          {
              identity.fetchTemplates[7] ^= 1;
          } },
        { "metadata", [](CorpusVertexIdentity& identity)
          {
              identity.vertexMetadata[10] ^= 1;
          } },
        { "literal table presence", [](CorpusVertexIdentity& identity)
          {
              identity.definitions.present = true;
          } },
        { "literal values", [](CorpusVertexIdentity& identity)
          {
              identity.definitions.floats.push_back({ 0, { 1, 2, 3, 4 } });
          } },
        { "literal pass", [](CorpusVertexIdentity& identity)
          {
              identity.definitionsRead = false;
          } },
    };
    for (const auto& [name, edit] : edits)
    {
        const auto stale_build = buildDirect(form, parts, memory, edit);
        UNSCOPED_INFO(std::string("an identity with other ") + name + " is refused");
        REQUIRE((!stale_build.built && stale_build.detail == stale));
    }
    // The draw's own captured shader objects answer for it: the live binding
    // may change once the inputs are read, and must not change the draw.
    {
        auto       live                         = memoryFor(form);
        auto       flipped                      = false;
        const auto base                         = readerFor(live);
        ReadMemory flipping                     = base;
        static_cast<GuestMemoryRead&>(flipping) = [&](std::uint64_t address, std::uint64_t size, bool physical) -> GuestBytes
        {
            auto bytes = base(address, size, physical);
            // Once the 0x3500-byte shadow is read, the live binding moves to a
            // vertex object holding other words.
            if (!flipped && !physical && address == kG && size == 0x3500)
            {
                flipped = true;
                put(live.At(kG, false), 0x3198, 0x1234);
            }
            return bytes;
        };
        const auto             family = form.family == "panel"   ? MakeSolidPanelCorpusDrawFamily(flipping, parts.pack, digestOf(form))
                                        : form.family == "label" ? MakeLabelCorpusDrawFamily(flipping, parts.pack, digestOf(form))
                                                                 : MakeGfxCorpusDrawFamily(flipping, parts.pack, gfxFormsOf(form));
        NativeDrawReplayRecipe recipe;
        std::string            detail;
        const auto             result = family(submissionFor(form), recipe, detail);
        UNSCOPED_INFO("a binding changed after the snapshot does not change the draw: " + detail);
        REQUIRE((flipped && result == NativeDrawFamilyResult::Built));
    }
}

// An earlier refusal comes before the identity is read, as in the catalog path,
// and a refusal of the identity read itself is the family's.
void errorOrder(const Form& form, const std::function<void(SolidDrawInputs&)>& breakTuple, const char* tupleCode, bool tupleFirst)
{
    const auto parts  = partsFor(form);
    auto       memory = memoryFor(form);
    const auto early  = buildDirect(form, parts, memory, {}, breakTuple);
    UNSCOPED_INFO("the tuple is refused at the catalog's place: " + early.detail);
    REQUIRE((!early.built && early.identityReads == 0U && startsWith(early.detail, tupleCode)));
    // A shadow with a zpass bit is refused for it, even with a bad tuple after it.
    const auto zpass = buildDirect(form, parts, memory, {}, [&](SolidDrawInputs& inputs)
                                   {
                                       inputs.state[0x2ABC] |= 0x40;
                                   });
    UNSCOPED_INFO("a zpass draw is refused before any identity read: " + zpass.detail);
    REQUIRE((!zpass.built && zpass.identityReads == 0 && zpass.detail.find("conditional_or_recorded_shader") != std::string::npos));
    // The catalog meets the tuple before the zpass check for the panel and label, after it for GFx.
    const auto both = buildDirect(form, parts, memory, {}, [&](SolidDrawInputs& inputs)
                                  {
                                      breakTuple(inputs);
                                      inputs.state[0x2ABC] |= 0x40;
                                  });
    UNSCOPED_INFO("the first-met refusal is named: " + both.detail);
    REQUIRE((!both.built && (tupleFirst ? startsWith(both.detail, tupleCode) : both.detail.find("conditional_or_recorded_shader") != std::string::npos)));
}

// A stage the family does not pair with the draw's own is refused.
void unlistedPair(const Form& form)
{
    const auto parts  = partsFor(form, { .pair = false });
    auto       memory = memoryFor(form);
    const auto out    = callFamily(form, parts.pack, memory);
    UNSCOPED_INFO("a pair the family does not list is refused");
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == form.family + "_corpus_pair_unlisted"));
}

// The bound texture's descriptor words reach the zero-bias guard.
void biasGuard(const Form& form, std::uint32_t slot = 0)
{
    const auto parts    = partsFor(form, { .zeroBias = true });
    auto       unbiased = memoryFor(form);
    {
        const auto out = callFamily(form, parts.pack, unbiased);
        UNSCOPED_INFO("a zero-bias stage builds with an unbiased descriptor");
        REQUIRE(out.result == NativeDrawFamilyResult::Built);
    }
    auto biased = memoryFor(form);
    put(biased.At(kG, false), 0x480 + (slot * 6 + 4) * 4, (slot ? form.secondFetch : form.fetch)[4] | (3U << 12));
    const auto out = callFamily(form, parts.pack, biased);
    UNSCOPED_INFO("a zero-bias stage refuses the biased descriptor the draw bound in slot " + std::to_string(slot));
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == form.family + "_recipe_rejected: descriptor_lod_bias_nonzero"));
}

void admission()
{
    const auto                            form        = panelForm();
    const auto                            parts       = partsFor(form);
    const auto                            panelDigest = digestOf(form);
    std::string                           summary, error;
    const std::array<NativeCorpusForm, 1> forms{ { { panelDigest, 0, 2 } } };
    UNSCOPED_INFO("the family's own form admits: " + error);
    REQUIRE((CheckNativeCorpusFamily(*parts.pack, "panel", "panel.corpus.v1", forms, summary, error) && summary == "(1 forms, 1 pairs)"));
    const auto refused = [&](const char* name, const NativeCorpusPack& pack, std::string_view family, std::string_view contract, std::span<const NativeCorpusForm> asked, const std::string& expected)
    {
        std::string text;
        const bool  admitted = CheckNativeCorpusFamily(pack, family, contract, asked, summary, text);
        UNSCOPED_INFO(std::string(name) + ": " + text);
        return !admitted && text == expected;
    };
    REQUIRE(refused("another contract", *parts.pack, "panel", "panel.corpus.v0", forms, "panel_family_contract: panel.corpus.v1"));
    REQUIRE(refused("a family the pack lacks", *parts.pack, "label", "label.corpus.v1", forms, "label_family_missing"));
    const std::string                     prefix = digestOf(form).substr(0, 16);
    const std::array<NativeCorpusForm, 1> other{ { { "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 0, 2 } } };
    REQUIRE(refused("a pixel stage the pack lacks", *parts.pack, "panel", "panel.corpus.v1", other, "panel_family_pixel: 0123456789abcdef"));
    const std::array<NativeCorpusForm, 1> textured{ { { panelDigest, 1, 2 } } };
    REQUIRE(refused("a texture the stage does not sample", *parts.pack, "panel", "panel.corpus.v1", textured, "panel_family_texture_slot: ps-main"));
    const std::array<NativeCorpusForm, 1> threeFetches{ { { panelDigest, 0, 3 } } };
    REQUIRE(refused("a vertex stage of another fetch count", *parts.pack, "panel", "panel.corpus.v1", threeFetches, "panel_family_pairs: " + prefix));
    const auto unpaired = partsFor(form, { .pair = false });
    REQUIRE(refused("a family without the pair", *unpaired.pack, "panel", "panel.corpus.v1", forms, "panel_family_pairs: " + prefix));
    // The pixel stage must export every color target the family binds (RT0); further exports are discarded.
    for (const char* exports : { "[0, 1]", "[0, 1, 2, 3]" })
        REQUIRE((CheckNativeCorpusFamily(*partsFor(form, { .colorTargets = exports }).pack, "panel", "panel.corpus.v1", forms, summary, error)));
    const auto panelNoRt0 = partsFor(form, { .colorTargets = "[1]" });
    REQUIRE(refused("a panel pixel stage without RT0", *panelNoRt0.pack, "panel", "panel.corpus.v1", forms, "panel_family_color_targets: ps-main"));
    const auto                            label       = labelForm();
    const auto                            labelDigest = digestOf(label);
    const auto                            labelNoRt0  = partsFor(label, { .colorTargets = "[2]" });
    const std::array<NativeCorpusForm, 1> labelForms{ { { labelDigest, 1, 3 } } };
    REQUIRE(refused("a label pixel stage without RT0", *labelNoRt0.pack, "label", "label.corpus.v1", labelForms, "label_family_color_targets: ps-main"));
    REQUIRE((CheckNativeCorpusFamily(*partsFor(label, { .colorTargets = "[0, 1]" }).pack, "label", "label.corpus.v1", labelForms, summary, error)));
    // Plain fetch sites may write one register: each writes it at its own place in the program.
    const bool sharedRegister = CheckNativeCorpusFamily(*partsFor(label, { .sharedDestination = true }).pack, "label", "label.corpus.v1", labelForms, summary, error);
    UNSCOPED_INFO("a vertex stage whose plain fetches write one register: " + error);
    REQUIRE(sharedRegister);
    const auto                            gfx       = gfxForm();
    const auto                            gfxNoRt0  = partsFor(gfx, { .colorTargets = "[1]" });
    const auto                            gfxDigest = digestOf(gfx);
    const std::array<NativeCorpusForm, 1> gfxForms{ { { gfxDigest, gfx.textures, gfx.stride / 4 } } };
    REQUIRE(refused("a GFx pixel stage without RT0", *gfxNoRt0.pack, "gfx", "gfx.corpus.v1", gfxForms, "gfx_family_color_targets: ps-main"));
    const bool gfxExtra = CheckNativeCorpusFamily(*partsFor(gfx, { .colorTargets = "[0, 1]" }).pack, "gfx", "gfx.corpus.v1", gfxForms, summary, error);
    UNSCOPED_INFO("a GFx pixel stage with extra exports: " + error);
    REQUIRE(gfxExtra);
    // The shared check admits only 2D pixel slots, so every family that uses it refuses a 1d one.
    const auto oneDLabel = partsFor(label, { .oneD = true });
    REQUIRE(refused("a 1d texture slot", *oneDLabel.pack, "label", "label.corpus.v1", labelForms, "label_family_texture_slot: ps-main"));
    const auto                            slotTwo = partsFor(label, { .pixelSlots = { 1 } });
    const std::array<NativeCorpusForm, 1> labelAsked{ { { labelDigest, 1, 3 } } };
    REQUIRE(refused("a texture at slot 1 for a slot 0 form", *slotTwo.pack, "label", "label.corpus.v1", labelAsked, "label_family_texture_slot: ps-main"));

    // The registered admissions pin the real pixel words and their contracts.

    struct Case
    {
        NativeDrawFamilyRegistration registration;
        Form                         form;
        std::string                  digestPrefix;
    };

    const std::array<Case, 3> cases{ { { SolidPanelDrawFamily(), form, std::string(kSolidPanelPixelWordDigest.substr(0, 16)) },
                                       { LabelDrawFamily(), label, std::string(kLabelPixelWordDigest.substr(0, 16)) },
                                       { GfxDrawFamily(), gfx, std::string(kGfxPixelWordDigest.substr(0, 16)) } } };
    for (const auto& item : cases)
    {
        const auto name = item.form.family;
        REQUIRE(item.registration.admitPack);
        NativeDrawFamily family;
        std::string      message;
        FakeMemory       memory;
        const auto       read    = readerFor(memory);
        const auto       ownPack = partsFor(item.form).pack;
        UNSCOPED_INFO(name + " admission refuses a pack that lacks its real stages: " + message);
        REQUIRE((!item.registration.admitPack(ownPack, read, family, summary, message) && message == name + "_family_pixel: " + item.digestPrefix && !family));
        const auto wrong = partsFor(item.form, { .contract = name + ".corpus.v0" }).pack;
        UNSCOPED_INFO(name + " admission refuses another contract: " + message);
        REQUIRE((!item.registration.admitPack(wrong, read, family, summary, message) && message == name + "_family_contract: " + name + ".corpus.v0"));
        // The pack of another family has no manifest for this one.
        const auto foreign = partsFor(item.form.family == "label" ? panelForm() : labelForm()).pack;
        UNSCOPED_INFO(name + " admission refuses a pack without its manifest: " + message);
        REQUIRE((!item.registration.admitPack(foreign, read, family, summary, message) && message == name + "_family_missing"));
    }
}

// The same form with two interpolator inputs: its VS and PS metadata carry them.
Form withInputs(Form form)
{
    form.psInputs = 2;
    return form;
}

// The pixel interface words and the VS linkage lists of an unlinked draw are
// read on the corpus route alone: the catalog route reads what it always read.
void pixelInterfaceRead()
{
    for (const auto& form : { withInputs(panelForm()), withInputs(labelForm()), withInputs(gfxForm()) })
        for (const bool corpus : { false, true })
        {
            auto memory = memoryFor(form);
            // The metadata through the fetch records; the corpus route adds the
            // interpolator words and the one list word.
            const std::size_t base = 36 + form.elements.size() * 4, vertexSize = corpus ? base + 2 * 4 + 4 : base;
            Bytes             pixel, vertex;
            if (form.family == "panel")
            {
                const auto inputs = readInputs<SolidDrawInputs>(form, memory, corpus);
                pixel             = inputs.pixelMetadata;
                vertex            = inputs.vertexMetadata;
            }
            else if (form.family == "label")
            {
                const auto inputs = readInputs<LabelDrawInputs>(form, memory, corpus);
                pixel             = inputs.pixelMetadata;
                vertex            = inputs.vertexMetadata;
            }
            else
            {
                const auto inputs = readInputs<GfxDrawInputs>(form, memory, corpus);
                pixel             = inputs.pixelMetadata;
                vertex            = inputs.vertexMetadata;
            }
            UNSCOPED_INFO(form.family + (corpus ? " corpus" : " catalog") + " read extents");
            REQUIRE((pixel.size() == (corpus ? 40U : 32U) && vertex.size() == vertexSize));
            if (corpus)
                REQUIRE((word(pixel, 32) == 0x11110000 && word(pixel, 36) == 0x11110101));
        }
}

// A draw whose pixel metadata object ends at its header is still read by the
// catalog route, which never asked for the words past it; the corpus route
// refuses it at read time.
void shortPixelMetadata()
{
    for (const auto& base : { withInputs(panelForm()), withInputs(labelForm()), withInputs(gfxForm()) })
        for (const bool corpus : { false, true })
        {
            auto memory = memoryFor(base);
            memory.At(kPs + 0x100 + 40, false).resize(32);
            const auto  s = submissionFor(base);
            const auto& r = s.arguments;
            std::string error;
            bool        read      = false;
            std::size_t pixelSize = 0;
            if (base.family == "panel")
            {
                SolidDrawInputs          inputs;
                const IndexedUpArguments arguments{ r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], base.stride, s.caller };
                read      = ReadSolidDrawInputs(arguments, readerFor(memory), inputs, error, digestOf(base), corpus) && inputs.inputsComplete;
                pixelSize = inputs.pixelMetadata.size();
            }
            else if (base.family == "label")
            {
                LabelDrawInputs inputs;
                read      = ReadLabelDrawInputsForDigest(digestOf(base), s, readerFor(memory), inputs, error, corpus) && inputs.inputsComplete;
                pixelSize = inputs.pixelMetadata.size();
            }
            else
            {
                GfxDrawInputs inputs;
                read      = ReadGfxDrawInputs(s, readerFor(memory), *gfxFormsOf(base), inputs, error, corpus) && inputs.inputsComplete;
                pixelSize = inputs.pixelMetadata.size();
            }
            UNSCOPED_INFO(base.family + (corpus ? " corpus" : " catalog") + " read of a short pixel metadata object: " + error);
            const std::string code = base.family == "panel" ? "adapter_pixel_metadata_extent" : base.family + "_pixel_metadata_extent";
            REQUIRE((corpus ? (!read && error == code) : (read && pixelSize == 32)));
        }
}

// A form with two interpolator inputs resolves and builds through its family.
void buildsWithInputs(const Form& form)
{
    builds(withInputs(form), std::uint32_t(form.elements.size()));
}

// The linkage data of an unlinked draw is part of what the identity must still
// match: a change to an interpolator word or its list after the inputs were
// read is stale.
void staleLinkage(const Form& base)
{
    const auto form   = withInputs(base);
    const auto parts  = partsFor(form);
    const auto at     = 36 + form.elements.size() * 4;
    const auto stale  = form.family + "_corpus_identity_stale";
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
        REQUIRE((!out.built && out.detail == stale));
    }
}

// A declaration offset the catalog's patch refuses is refused exactly, not
// after the resolver's rounding.
void exactOffsets(const Form& form)
{
    const auto parts  = partsFor(form);
    auto       memory = memoryFor(form);
    put(memory.At(kDeclaration, false), 52 + 12, form.elements[1].offset + 2);
    const auto out = callFamily(form, parts.pack, memory);
    UNSCOPED_INFO(form.family + " refuses a declaration offset the layout does not pin");
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == "adapter_attribute_offset"));
}

// The catalog's patch refuses a declaration offset before the GFx tuple check, so
// an invalid primitive with a bad offset reports the offset, with no identity read.
void offsetBeforeTuple(const Form& form)
{
    const auto parts  = partsFor(form);
    auto       memory = memoryFor(form);
    put(memory.At(kDeclaration, false), 52 + 12, form.elements[1].offset + 2);
    const auto out = buildDirect(form, parts, memory, {}, [](SolidDrawInputs& inputs)
                                 {
                                     inputs.arguments.primitive = 6;
                                 });
    UNSCOPED_INFO("the offset is reported before the tuple: " + out.detail);
    REQUIRE((!out.built && out.identityReads == 0 && out.detail == "adapter_attribute_offset"));
}

// A pair whose vertex stage cannot serve the form fails admission, not the draw.
void wrongPairs(const Form& form)
{
    const auto                            digest = digestOf(form);
    const auto                            name   = form.family;
    const std::array<NativeCorpusForm, 1> forms{ { { digest, form.textures, std::uint32_t(form.elements.size()) } } };
    std::string                           summary, error;
    {
        const auto parts    = partsFor(form);
        const bool admitted = CheckNativeCorpusFamily(*parts.pack, name, familyContract(name), forms, summary, error);
        UNSCOPED_INFO(name + " admits its own pair: " + error);
        REQUIRE(admitted);
    }
    for (const auto& [what, options] : { std::pair<const char*, PackOptions>{ "a mini fetch", { .miniFetch = true } }, { "a predicated fetch", { .predicatedFetch = true } } })
    {
        const auto parts    = partsFor(form, options);
        const bool admitted = CheckNativeCorpusFamily(*parts.pack, name, familyContract(name), forms, summary, error);
        UNSCOPED_INFO(name + " refuses a pair with " + what + ": " + error);
        REQUIRE((!admitted && error == name + "_family_pairs: " + digest.substr(0, 16)));
    }
}

// A layout the form does not pin is refused under the family's own name, at the
// catalog's place: after the panel's viewport check, before the label's and GFx's
// fixed state.
void layoutMismatch(Form form, std::size_t element, std::uint32_t type, const std::string& code)
{
    form.elements[element].type = type;
    const auto parts            = partsFor(form);
    auto       memory           = memoryFor(form);
    const auto out              = callFamily(form, parts.pack, memory);
    UNSCOPED_INFO(form.family + " refuses another layout");
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == code));
    // Another refusal that the catalog meets first is named instead (the panel's
    // viewport shadow), or one it meets later is not (the label's and GFx's state).
    auto other = memoryFor(form);
    if (form.family == "panel")
        put(other.At(kG, false), 0x3168, 0x12345678);
    else
        put(other.At(kG, false), shadowOf(0x2204), 0x90000);
    const auto both = callFamily(form, parts.pack, other);
    UNSCOPED_INFO(form.family + " names the first-met refusal: " + both.detail);
    REQUIRE((both.result == NativeDrawFamilyResult::Refused &&
             (form.family == "panel" ? both.detail == "adapter_viewport_shadow_scale_mismatch" : both.detail == code)));
}

// The off-screen forms: the label's, and the GFx loading pair's alone.
void offscreen()
{
    const auto label = labelForm();
    const auto parts = partsFor(label);
    {
        auto  memory = memoryFor(label);
        auto& state  = memory.At(kG, false);
        put(state, shadowOf(0x2000), kLabelOffscreenForm.surfaceInfo);
        put(state, shadowOf(0x2002), kLabelOffscreenForm.depthInfo);
        setViewport(state, kLabelOffscreenForm.width, kLabelOffscreenForm.height);
        const auto out = callFamily(label, parts.pack, memory);
        UNSCOPED_INFO("the label's off-screen form builds at one sample");
        REQUIRE((out.result == NativeDrawFamilyResult::Built && out.recipe.width == 256 && out.recipe.height == 32 && out.recipe.sampleCount == 1));
        requireDecoded(label, out.recipe);
        auto  moved = memoryFor(label);
        auto& other = moved.At(kG, false);
        put(other, shadowOf(0x2000), kLabelOffscreenForm.surfaceInfo);
        put(other, shadowOf(0x2002), kLabelOffscreenForm.depthInfo);
        setViewport(other, 128, 32);
        const auto refused = callFamily(label, parts.pack, moved);
        UNSCOPED_INFO("a smaller off-screen viewport is refused for it");
        REQUIRE((refused.result == NativeDrawFamilyResult::Refused && startsWith(refused.detail, "label_offscreen_viewport")));
        auto  narrowMemory = memoryFor(label);
        auto& narrow       = narrowMemory.At(kG, false);
        put(narrow, shadowOf(0x2000), kLabelNarrowOffscreenForm.surfaceInfo);
        put(narrow, shadowOf(0x2002), kLabelNarrowOffscreenForm.depthInfo);
        setViewport(narrow, kLabelNarrowOffscreenForm.width, kLabelNarrowOffscreenForm.height);
        const auto narrowOut = callFamily(label, parts.pack, narrowMemory);
        UNSCOPED_INFO("the 128x32 off-screen form builds at one sample: " + narrowOut.detail);
        REQUIRE((narrowOut.result == NativeDrawFamilyResult::Built && narrowOut.recipe.width == 128 && narrowOut.recipe.height == 32 && narrowOut.recipe.sampleCount == 1));
    }
    const auto loading = gfxForm(), plain = gfxPlainForm();
    for (const auto* form : { &loading, &plain })
    {
        const auto gfxParts = partsFor(*form);
        auto       memory   = memoryFor(*form);
        auto&      state    = memory.At(kG, false);
        put(state, shadowOf(0x2000), kGfxOffscreenForm.surfaceInfo);
        put(state, shadowOf(0x2002), kGfxOffscreenForm.depthInfo);
        setViewport(state, kGfxOffscreenForm.viewportWidth, kGfxOffscreenForm.viewportHeight);
        const auto out = callFamily(*form, gfxParts.pack, memory);
        if (form == &loading)
        {
            UNSCOPED_INFO("the loading pair's off-screen form builds at one sample");
            REQUIRE((out.result == NativeDrawFamilyResult::Built && out.recipe.width == 928 && out.recipe.height == 688 && out.recipe.sampleCount == 1));
            requireDecoded(*form, out.recipe);
        }
        else
        {
            UNSCOPED_INFO("another pair keeps the presented form's refusal");
            REQUIRE((out.result == NativeDrawFamilyResult::Refused && startsWith(out.detail, "gfx_fixed_state 0x2000")));
        }
    }
}

// Runs `body` with every pack directory it makes removed afterwards.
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

const auto breakPrimitive = [](SolidDrawInputs& inputs)
{
    inputs.arguments.primitive = 6;
};

// ---------------------------------------------------------------------------
// The UI draw table over the corpus families: what a hit serves, and which
// input changes make it miss.

ReadMemory viewedReaderFor(FakeMemory& memory)
{
    ReadMemory read = readerFor(memory);
    read.view       = [&memory](std::uint64_t address, std::uint64_t size, bool physical) -> std::span<const std::uint8_t>
    {
        for (const auto& region : memory.regions)
            if (region.physical == physical && address >= region.address && address - region.address + size <= region.bytes.size())
                return { region.bytes.data() + (address - region.address), static_cast<std::size_t>(size) };
        return {};
    };
    return read;
}

// Whether the rigs' views serve a span of one 4 KiB block of virtual memory as the guest's do: any span in
// the block that touches a region is viewable, and the bytes no region holds read as zero. Without it a span
// is viewable only inside one region.
bool gBlockViews = false;
// Whether the rigs draw as the assembler does with the admission hand-off: a hit leaves its admission, which the
// draw then reports as its recipe, and the caller's own draw is checked to stay empty.
bool gAdmission = false;
// Whether the rigs draw as the assembler does with the split worker: the lookup runs with the thread's hit mode on,
// and a hit captured for the worker is finished from its block as the worker does, with the caller's draw checked
// to stay empty.
bool gSplit = false;

ReadMemory blockViewedReaderFor(FakeMemory& memory)
{
    ReadMemory read = viewedReaderFor(memory);
    read.view       = [&memory, plain = read.view](std::uint64_t address, std::uint64_t size, bool physical) -> std::span<const std::uint8_t>
    {
        if (physical || !size || (address >> 12) != ((address + size - 1) >> 12))
            return plain(address, size, physical);
        // The caller uses the span before it asks for another.
        thread_local Bytes block;
        const auto         base = address & ~std::uint64_t{ 0xFFF };
        block.assign(0x1000, 0);
        bool touched = false;
        for (const auto& region : memory.regions)
        {
            if (region.physical || region.address + region.bytes.size() <= base || region.address >= base + 0x1000)
                continue;
            touched = true;
            for (std::uint64_t at = std::max(region.address, base); at < std::min<std::uint64_t>(region.address + region.bytes.size(), base + 0x1000); ++at)
                block[at - base] = region.bytes[at - region.address];
        }
        if (!touched)
            return {};
        return { block.data() + (address - base), static_cast<std::size_t>(size) };
    };
    return read;
}

struct TableDraw
{
    UiDrawFastTable::Serve serve  = UiDrawFastTable::Serve::Miss;
    NativeDrawFamilyResult result = NativeDrawFamilyResult::NotMine;
    NativeDrawReplayRecipe recipe;
    std::string            detail;
    // With the hand-off: the admission a hit left, whose recipe `recipe` then is.
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
};

// The thread's hit mode as the assembler's Began sets it for a draw it may split, put back when it ends.
struct HitModeScope
{
    NativeDrawHitMode before = nativeDrawHitSlot.mode;

    explicit HitModeScope(bool on)
    {
        if (on)
            nativeDrawHitSlot.mode = NativeDrawHitMode::On;
    }

    ~HitModeScope()
    {
        nativeDrawHitSlot.mode = before;
    }

    HitModeScope(const HitModeScope&)            = delete;
    HitModeScope& operator=(const HitModeScope&) = delete;
};

// The composition's steps for one UI family at index 0: lookup, the family on a miss, finish.
TableDraw tableDraw(const UiDrawFastTable& table, const NativeDrawFamily& family, const NativeDrawSubmission& submission)
{
    TableDraw                  out;
    std::size_t                claimer = 0;
    UiDrawFastTable::Recording recording;
    UiHitAdmissionScope        scope(gAdmission);
    const HitModeScope         hitMode(gSplit);
    out.serve = table.Lookup(submission, 1, out.recipe, out.detail, claimer, recording);
    if (auto hit = TakeNativeDrawHit())
    {
        // As the assembler counts a staged hit it captured.
        ResolveUiHitStage(true);
        UNSCOPED_INFO("a hit captured for the worker leaves the caller's draw empty");
        REQUIRE(out.serve == UiDrawFastTable::Serve::Hit);
        REQUIRE((out.recipe.vertexConstants.empty() && out.recipe.pixelConstants.empty() && out.recipe.sharedConstants.empty() && out.recipe.indices.empty() && !out.recipe.sharedVertexShaderDxil && out.recipe.width == 0));
        std::string workerDetail;
        FinishHit(hit->block, out.recipe, workerDetail);
        UNSCOPED_INFO("the worker's detail is the entry's");
        REQUIRE(workerDetail == out.detail);
        ReleaseNativeDrawHit(std::move(hit));
        out.result = NativeDrawFamilyResult::Built;
        return out;
    }
    if (out.serve != UiDrawFastTable::Serve::Miss)
    {
        // As the assembler completes a compare-mode check with the served draw; with no worker it runs here.
        if (UiHitSplitCompareEnabled())
            PostUiHitCheck(TakeUiHitCheck(submission), out.recipe, out.detail);
        out.result    = NativeDrawFamilyResult::Built;
        out.admission = scope.Take();
        if (out.admission)
        {
            UNSCOPED_INFO("a hit that hands its admission over leaves the caller's draw as it was");
            REQUIRE((out.recipe.vertexConstants.empty() && out.recipe.pixelConstants.empty() && out.recipe.sharedConstants.empty() && out.recipe.indices.empty() && !out.recipe.sharedVertexShaderDxil && out.recipe.width == 0));
            out.recipe = out.admission->Recipe();
        }
        return out;
    }
    out.recipe = {};
    out.detail.clear();
    out.result       = family(submission, out.recipe, out.detail);
    const bool built = out.result == NativeDrawFamilyResult::Built;
    table.Finish(recording, submission, 1, built, built ? std::optional<std::size_t>(0) : std::nullopt, out.recipe, out.detail);
    return out;
}

// The group option and the kind of view the rigs have, put back when it ends.
struct ModeGuard
{
    ModeGuard(bool group, bool blocks, bool admission = false)
    {
        SetUiDrawFastGroupReads(group);
        gBlockViews = blocks;
        gAdmission  = admission;
    }

    ~ModeGuard()
    {
        SetUiDrawFastGroupReads(false);
        gBlockViews = false;
        gAdmission  = false;
    }

    ModeGuard(const ModeGuard&)            = delete;
    ModeGuard& operator=(const ModeGuard&) = delete;
};

// The split options and the rigs' hit mode, put back when it ends; the split counts start from zero.
struct SplitGuard
{
    SplitGuard(bool split, bool compare, bool hitMode = true)
    {
        // With the worker's default admission: direct.
        SetUiHitSplit(split, compare, true);
        gSplit = hitMode;
        static_cast<void>(TakeUiHitSplitCounts());
    }

    ~SplitGuard()
    {
        SetUiHitSplit(false, false);
        SetUiHitSplitPerturbForTest(false);
        gSplit = false;
    }

    SplitGuard(const SplitGuard&)            = delete;
    SplitGuard& operator=(const SplitGuard&) = delete;
};

struct TableGuard
{
    explicit TableGuard(bool enabled = true, std::uint32_t verify = 0)
    {
        SetUiDrawFast(enabled, verify);
    }

    ~TableGuard()
    {
        SetUiDrawFast(true, 0);
        SetUiDrawFastRoute(true, 0);
        SetUiTextureCacheRoute(true);
        SetUiDrawFastClassify(false);
    }
};

struct Rig
{
    Form                                        form;
    FakeMemory                                  memory;
    std::shared_ptr<NativeCorpusPack>           pack;
    std::unique_ptr<UiDrawFastTable>            table;
    NativeDrawFamily                            family;
    NativeDrawSubmission                        submission;
    std::shared_ptr<std::atomic<std::uint64_t>> mirror;
    // Whether the mirror holds textures yet, and the bytes it holds in place of memory's.
    bool                               mirrorOn = true;
    std::optional<Bytes>               mirrorBytes;
    std::function<void(std::uint64_t)> onView;

    explicit Rig(const Form& shape, bool mirrored = false, const PackOptions& options = {})
    : form(shape)
    , memory(memoryFor(shape))
    , pack(partsFor(shape, options).pack)
    , submission(submissionFor(shape))
    {
        auto read = gBlockViews ? blockViewedReaderFor(memory) : viewedReaderFor(memory);
        if (mirrored)
        {
            mirror                = std::make_shared<std::atomic<std::uint64_t>>(1);
            read.mirroredResource = [this](const GuestResourceRead& request) -> std::optional<GuestBytes>
            {
                if (request.kind != GuestResourceKind::Texture || !mirrorOn)
                    return std::nullopt;
                if (request.stamp)
                    *request.stamp = { mirror, mirror->load() };
                return GuestBytes(mirrorBytes ? *mirrorBytes : memory.Read(request.address, request.size, true));
            };
        }
        // A hook on every view of guest memory, for a test to change the guest between two reads of a lookup.
        read.view = [this, plain = read.view](std::uint64_t address, std::uint64_t size, bool physical)
        {
            if (onView)
                onView(address);
            return plain(address, size, physical);
        };
        table  = std::make_unique<UiDrawFastTable>(read);
        family = familyFor(form, pack, memory, table->Read());
    }

    Rig(const Rig&)            = delete;
    Rig& operator=(const Rig&) = delete;

    TableDraw Draw()
    {
        return tableDraw(*table, family, submission);
    }

    // The family's own recipe for the memory as it is, outside the table.
    NativeDrawReplayRecipe Rebuild()
    {
        NativeDrawReplayRecipe recipe;
        std::string            detail;
        const auto             result = familyFor(form, pack, memory, viewedReaderFor(memory))(submission, recipe, detail);
        UNSCOPED_INFO("rebuilt: " + detail);
        REQUIRE(result == NativeDrawFamilyResult::Built);
        return recipe;
    }

    Bytes& State()
    {
        return memory.At(kG, false);
    }
};

void requireSame(const NativeDrawReplayRecipe& a, const NativeDrawReplayRecipe& b)
{
    const auto* difference = NativeRecipeDifference(a, b);
    UNSCOPED_INFO(std::string("recipes differ in ") + (difference ? difference : ""));
    REQUIRE(!difference);
}

// The table holds an entry for the draw: two sightings built it, the third is served.
void sightings(Rig& rig)
{
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.table->Counters(false).admitted == 0);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.table->Counters(false).admitted == 1);
    const auto third = rig.Draw();
    REQUIRE(third.serve == UiDrawFastTable::Serve::Hit);
    requireSame(third.recipe, rig.Rebuild());
}

// One input changes: the draw misses for `cause`, builds what the families build, and
// serves again once the input is back.
void missesWhen(Rig& rig, const char* name, const std::function<void()>& change, const std::function<void()>& revert, std::uint64_t UiDrawFastCounters::* cause)
{
    UNSCOPED_INFO(std::string("a changed ") + name);
    const auto before = rig.table->Counters(false).*cause;
    change();
    const auto out = rig.Draw();
    REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.table->Counters(false).*cause == before + 1);
    if (out.result == NativeDrawFamilyResult::Built)
        requireSame(out.recipe, rig.Rebuild());
    revert();
    UNSCOPED_INFO(std::string("the ") + name + " put back");
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Hit);
}

void tableHits(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    Rig        rig(form);
    rig.table->NameFamily(0, form.family);
    sightings(rig);
    const auto counters = rig.table->Counters(false);
    REQUIRE((counters.hits == 1 && counters.families[0].hits == 1 && counters.families[0].misses == 2));

    const auto flip = [&](std::uint64_t address, bool physical, std::size_t at)
    {
        rig.memory.At(address, physical)[at] ^= 0x5A;
    };
    const auto missWith = [&](const char* name, std::uint64_t address, bool physical, std::size_t at)
    {
        missesWhen(
            rig, name, [&]
            {
                flip(address, physical, at);
            },
            [&]
            {
                flip(address, physical, at);
            },
            &UiDrawFastCounters::reads);
    };
    // The guest rewrites the shader objects' reference counts and fences as it draws; those bytes are not compared.
    for (const auto object : { kVs, kPs })
    {
        flip(object, false, 0);
        const auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::Hit);
        requireSame(out.recipe, rig.Rebuild());
        flip(object, false, 0);
    }
    missWith("shader object resource pointer", kVs, false, 35);
    missWith("vertex byte", kVertices, false, 1);
    missWith("vertex shader code byte", kVsResource, true, form.vsBytes - 1);
    missWith("pixel shader code byte", kPsResource, true, 0);
    missWith("pixel shader metadata", kPs + 0x100 + 40, false, 7);
    missWith("declaration word", kDeclaration, false, 53);
    if (form.indexCount)
        missWith("index byte", kIndices, false, 1);
    if (form.textures)
        missWith("texture byte", textureAddress(form.fetch), true, 5);
    for (const auto reg : { 0x2082u, 0x2104u })
        missesWhen(
            rig, "state register", [&]
            {
                rig.State()[shadowOf(reg) + 3] ^= 1;
            },
            [&]
            {
                rig.State()[shadowOf(reg) + 3] ^= 1;
            },
            &UiDrawFastCounters::state);
    if (form.textures)
        missesWhen(
            rig, "texture fetch word", [&]
            {
                rig.State()[0x480 + 7] ^= 1;
            },
            [&]
            {
                rig.State()[0x480 + 7] ^= 1;
            },
            &UiDrawFastCounters::state);
    missesWhen(
        rig, "program object", [&]
        {
            rig.State()[0x3198 + 3] ^= 1;
        },
        [&]
        {
            rig.State()[0x3198 + 3] ^= 1;
        },
        &UiDrawFastCounters::state);
    // A draw of another shape does not find the entry.
    auto other = rig.submission;
    other.arguments[3] += 4;
    const auto before = rig.table->Counters(false).noEntry;
    REQUIRE(tableDraw(*rig.table, rig.family, other).serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.table->Counters(false).noEntry == before + 1);
}

// Constants and the clip plane are refreshed, not keyed: a hit serves what the families build now.
void tableRefreshes(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    Rig        rig(form);
    sightings(rig);
    for (const std::size_t offset : { 0x780, 0x7F4, 0x1000, 0x257C, 0x2820, 0x282C })
    {
        UNSCOPED_INFO(std::format("word {:#x}", offset));
        const auto old = word(rig.State(), offset);
        put(rig.State(), offset, std::bit_cast<std::uint32_t>(3.5F + float(offset)));
        const auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::Hit);
        requireSame(out.recipe, rig.Rebuild());
        put(rig.State(), offset, old);
    }
}

// Every shadow word the table neither keys nor refreshes: changing it must not change what the families build.
void tableUnkeyedWords(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    Rig        rig(form);
    sightings(rig);
    const auto  keyed     = UiDrawShadowReads((1U << form.textures) - 1);
    std::size_t perturbed = 0;
    for (std::size_t offset = 0; offset < 0x3500; offset += 4)
    {
        if (keyed.Has(offset) || (offset >= 0x780 && offset < 0x2580) || (offset >= 0x2820 && offset < 0x2830))
            continue;
        const auto old = word(rig.State(), offset);
        for (const std::uint32_t value : { ~old, old ^ 1U })
        {
            put(rig.State(), offset, value);
            const auto out = rig.Draw();
            UNSCOPED_INFO(std::format("unkeyed word {:#x} = {:#x}", offset, value));
            REQUIRE(out.serve == UiDrawFastTable::Serve::Hit);
            requireSame(out.recipe, rig.Rebuild());
            ++perturbed;
        }
        put(rig.State(), offset, old);
    }
    REQUIRE(perturbed > 1000);
}

// The render-target copy registers and the words the metadata fold overwrites are no input: a repeat that
// differs in one alone is a verified hit equal to the families' build, while a word that selects the target,
// the scissor, the blend or the viewport still misses.
void tableCopyWords(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard(true, 1);
    Rig        rig(form);
    rig.table->NameFamily(0, form.family);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    std::uint64_t verified = 0;
    for (const std::size_t offset : { 0x2A18, 0x2A1C, 0x2A44, 0x2920, 0x2924, 0x2928 })
    {
        UNSCOPED_INFO(std::format("word {:#x}", offset));
        const auto old = word(rig.State(), offset);
        put(rig.State(), offset, ~old);
        const auto served = rig.Draw();
        REQUIRE(served.serve == UiDrawFastTable::Serve::HitVerify);
        const auto rebuilt = rig.Rebuild();
        requireSame(served.recipe, rebuilt);
        rig.table->Judge(0, served.recipe, served.detail, rebuilt, served.detail, true, rig.submission);
        put(rig.State(), offset, old);
        ++verified;
    }
    const auto counters = rig.table->Counters(false);
    REQUIRE((counters.verified == verified && counters.mismatches == 0));
    for (const std::size_t offset : { 0x28C4, 0x28C8, 0x290C, 0x2914, 0x3168 })
    {
        UNSCOPED_INFO(std::format("word {:#x}", offset));
        const auto before = rig.table->Counters(false).state;
        const auto old    = word(rig.State(), offset);
        put(rig.State(), offset, old ^ 1U);
        const auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
        REQUIRE(rig.table->Counters(false).state == before + 1);
        put(rig.State(), offset, old);
        REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::HitVerify);
    }
}

void tableOff(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard(false);
    Rig        rig(form);
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto out = rig.Draw();
        REQUIRE((out.serve == UiDrawFastTable::Serve::Miss && out.result == NativeDrawFamilyResult::Built));
    }
    const auto counters = rig.table->Counters(false);
    REQUIRE((counters.lookups == 0 && counters.hits == 0 && counters.admitted == 0));
}

// The UI table's own switch and verify interval act without the shared ones.
void tableRoute(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    {
        SetUiDrawFastRoute(false);
        Rig rig(form);
        for (unsigned i = 0; i < 4; ++i)
            REQUIRE((rig.Draw().serve == UiDrawFastTable::Serve::Miss));
        const auto counters = rig.table->Counters(false);
        REQUIRE((counters.lookups == 0 && counters.admitted == 0));
    }
    {
        SetUiDrawFastRoute(true, 0);
        SetUiTextureCacheRoute(false);
        Rig rig(form);
        sightings(rig);
        SetUiTextureCacheRoute(true);
    }
    SetUiDrawFastRoute(true, 1);
    Rig rig(form);
    rig.table->NameFamily(0, form.family);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    for (unsigned i = 0; i < 3; ++i)
    {
        const auto served = rig.Draw();
        REQUIRE(served.serve == UiDrawFastTable::Serve::HitVerify);
        auto stale = served.recipe;
        stale.width += 1;
        rig.table->Judge(0, stale, served.detail, rig.Rebuild(), served.detail, true, rig.submission);
    }
    const auto counters = rig.table->Counters(false);
    REQUIRE((counters.hits == 3 && counters.verified == 3 && counters.mismatches == 3));
    REQUIRE(counters.causes.size() == 1);
    REQUIRE(counters.causes[0].find(form.family) != std::string::npos);
    REQUIRE(counters.causes[0].find("recipe ") != std::string::npos);
    REQUIRE(counters.causes[0].find(std::format("{:#010x}", rig.submission.caller)) != std::string::npos);
    REQUIRE((!counters.callers.empty() && counters.callers[0].caller == rig.submission.caller && counters.callers[0].hits == 3 && counters.callers[0].lookups == 5));
    REQUIRE(counters.Format().find(std::format("{:08X}", rig.submission.caller)) != std::string::npos);
}

void tableVerify(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard(true, 1);
    Rig        rig(form);
    rig.table->NameFamily(0, form.family);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    const auto served = rig.Draw();
    REQUIRE(served.serve == UiDrawFastTable::Serve::HitVerify);
    const auto rebuilt = rig.Rebuild();
    rig.table->Judge(0, served.recipe, served.detail, rebuilt, served.detail, true, rig.submission);
    auto counters = rig.table->Counters(false);
    REQUIRE((counters.verified == 1 && counters.mismatches == 0));
    // A served recipe that is not the build's is counted, with its cause.
    auto stale = served.recipe;
    stale.width += 1;
    rig.table->Judge(0, stale, served.detail, rebuilt, served.detail, true, rig.submission);
    rig.table->Judge(0, served.recipe, served.detail + "x", rebuilt, served.detail, true, rig.submission);
    rig.table->Judge(0, served.recipe, served.detail, rebuilt, served.detail, false, rig.submission);
    counters = rig.table->Counters(false);
    REQUIRE((counters.verified == 4 && counters.mismatches == 3 && counters.causes.size() == 3));
}

// The draw's states told apart by the low bits of one vertex byte, which the entry compares: state 0 is the bytes
// as they are, and the returned function sets the draw to another.
std::function<void(unsigned)> vertexStates(Rig& rig)
{
    const auto base = rig.memory.At(kVertices, false)[3];
    return [&rig, base](unsigned state)
    {
        rig.memory.At(kVertices, false)[3] = static_cast<std::uint8_t>(base ^ state);
    };
}

// A call shape keeps several entries, one per state of its inputs: states that alternate at one call site are
// each served once recorded, every hit equals the families' build for that state, the way hit longest ago is the
// one replaced, and the verify interval compares every Nth hit of any way.
void tableWays(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    Rig        rig(form);
    rig.table->NameFamily(0, form.family);
    const auto select = vertexStates(rig);
    // The draw, with its recipe equal to what the families build for the state now.
    const auto draw = [&](unsigned state)
    {
        select(state);
        auto out = rig.Draw();
        UNSCOPED_INFO(std::format("state {} builds: {}", state, out.detail));
        REQUIRE(out.result == NativeDrawFamilyResult::Built);
        requireSame(out.recipe, rig.Rebuild());
        return out.serve;
    };
    // Draws a state until it is served, at most `most` misses first.
    const auto file = [&](unsigned state, unsigned most)
    {
        unsigned misses = 0;
        while (draw(state) == UiDrawFastTable::Serve::Miss)
            REQUIRE(++misses <= most);
        return misses;
    };

    // Two and then three states that alternate are served after the first round each.
    select(0);
    sightings(rig);
    for (const unsigned states : { 2U, 3U })
    {
        UNSCOPED_INFO(std::format("{} alternating states", states));
        for (unsigned state = 1; state < states; ++state)
            REQUIRE(file(state, 3) <= 3);
        for (unsigned round = 0; round < 3; ++round)
            for (unsigned state = 0; state < states; ++state)
                REQUIRE(draw(state) == UiDrawFastTable::Serve::Hit);
    }
    auto counters = rig.table->Counters(false);
    UNSCOPED_INFO("three entries of one shape, none replaced");
    REQUIRE((counters.entries == 3 && counters.shapes == 1 && counters.admitted == 3 && counters.replaced == 0));
    std::uint64_t byWay = 0;
    for (const auto hits : counters.wayHits)
        byWay += hits;
    REQUIRE((byWay == counters.hits && counters.wayHits[0] > 0 && counters.wayHits[1] > 0 && counters.wayHits[2] > 0 && counters.wayHits[3] == 0));

    // The way hit longest ago is replaced: with the ways full, the one a draw has not touched goes.
    for (unsigned state = 3; state < kUiDrawFastWays; ++state)
        REQUIRE(file(state, 3) <= 3);
    counters = rig.table->Counters(false);
    REQUIRE((counters.entries == kUiDrawFastWays && counters.replaced == 0));
    REQUIRE(draw(0) == UiDrawFastTable::Serve::Hit);
    REQUIRE(draw(1) == UiDrawFastTable::Serve::Hit);
    // Order now: 1, 0, then the states 3.. and 2, the oldest last.
    const auto readMisses = rig.table->Counters(false).reads;
    REQUIRE(file(kUiDrawFastWays, 3) <= 3);
    counters = rig.table->Counters(false);
    UNSCOPED_INFO("the new state replaced one way, and the way hit longest ago was the one");
    REQUIRE((counters.replaced == 1 && counters.entries == kUiDrawFastWays && counters.reads > readMisses));
    REQUIRE(draw(kUiDrawFastWays) == UiDrawFastTable::Serve::Hit);
    REQUIRE(draw(0) == UiDrawFastTable::Serve::Hit);
    REQUIRE(draw(1) == UiDrawFastTable::Serve::Hit);
    REQUIRE(draw(3) == UiDrawFastTable::Serve::Hit);
    UNSCOPED_INFO("state 2 was the least recently hit and is gone");
    REQUIRE(draw(2) == UiDrawFastTable::Serve::Miss);

    // A call shape never seen is counted as a first sighting, its second as a known one.
    auto other = rig.submission;
    other.arguments[3] += 4;
    const auto before = rig.table->Counters(false);
    REQUIRE(tableDraw(*rig.table, rig.family, other).serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(tableDraw(*rig.table, rig.family, other).serve == UiDrawFastTable::Serve::Miss);
    counters = rig.table->Counters(false);
    REQUIRE((counters.noEntryFirst == before.noEntryFirst + 1 && counters.noEntryKnown == before.noEntryKnown + 1));
    REQUIRE(counters.Format().find("way_hits=") != std::string::npos);
}

// The verify interval names every Nth hit whatever way serves it, and a hit it names is a hit that equals the build.
void tableWaysVerify(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard(true, 2);
    Rig        rig(form);
    rig.table->NameFamily(0, form.family);
    const auto select = vertexStates(rig);
    for (unsigned round = 0; round < 6; ++round)
        for (unsigned state = 0; state < 2; ++state)
        {
            select(state);
            const auto out = rig.Draw();
            if (out.serve == UiDrawFastTable::Serve::HitVerify)
            {
                const auto rebuilt = rig.Rebuild();
                requireSame(out.recipe, rebuilt);
                rig.table->Judge(0, out.recipe, out.detail, rebuilt, out.detail, true, rig.submission);
            }
        }
    const auto counters = rig.table->Counters(false);
    UNSCOPED_INFO("every second hit was named, in both ways, and none differed");
    REQUIRE((counters.hits >= 6 && counters.verified == counters.hits / 2 && counters.mismatches == 0));
    REQUIRE((counters.wayHits[0] > 0 && counters.wayHits[1] > 0));
}

// With the table off no way is made or hit.
void tableWaysOff(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard(false);
    Rig        rig(form);
    const auto select = vertexStates(rig);
    for (unsigned round = 0; round < 4; ++round)
        for (unsigned state = 0; state < 2; ++state)
        {
            select(state);
            REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
        }
    const auto counters = rig.table->Counters(false);
    REQUIRE((counters.lookups == 0 && counters.admitted == 0 && counters.entries == 0 && counters.wayHits[0] == 0 && counters.replaced == 0));
}

// Whether two shadows hold the same constant words a hit refreshes: the float constant files and user clip plane 0.
bool sameConstants(const Bytes& a, const Bytes& b)
{
    return std::equal(a.begin() + 0x780, a.begin() + 0x2580, b.begin() + 0x780) && std::equal(a.begin() + 0x2820, a.begin() + 0x2830, b.begin() + 0x2820);
}

// What a hit has served since the table first kept entries: the recipe recorded for the draw, copied, with the
// constants refreshed from the shadow as it is now when they are not the ones it was recorded with.
NativeDrawReplayRecipe servedReference(const NativeDrawReplayRecipe& recorded, const Bytes& recordedShadow, const Bytes& shadow)
{
    auto recipe = recorded;
    if (!sameConstants(recordedShadow, shadow))
        RefreshNativeRecipeConstants(shadow, recipe);
    return recipe;
}

// Every field a hit hands the worker: the recipe's content, the payloads it shares and owns, and its detail.
void requireExactly(const NativeDrawReplayRecipe& a, const NativeDrawReplayRecipe& b)
{
    requireSame(a, b);
    REQUIRE(a.sharedVertexData == b.sharedVertexData);
    REQUIRE(a.sharedIndices == b.sharedIndices);
    REQUIRE(a.sharedVertexShaderDxil == b.sharedVertexShaderDxil);
    REQUIRE(a.sharedPixelShaderDxil == b.sharedPixelShaderDxil);
    REQUIRE(a.shaderVersion == b.shaderVersion);
    REQUIRE(a.vertexShaderDxil == b.vertexShaderDxil);
    REQUIRE(a.pixelShaderDxil == b.pixelShaderDxil);
    REQUIRE(a.vertexData == b.vertexData);
    REQUIRE(a.indices == b.indices);
    REQUIRE(a.vertexConstants == b.vertexConstants);
    REQUIRE(a.pixelConstants == b.pixelConstants);
    REQUIRE(a.sharedConstants == b.sharedConstants);
    REQUIRE(a.vertexConstants.size() == a.vertexConstants.capacity());
    for (std::size_t slot = 0; slot < a.textures.size(); ++slot)
    {
        REQUIRE(a.textures[slot].bytes == b.textures[slot].bytes);
        REQUIRE(a.textures[slot].sharedBytes == b.textures[slot].sharedBytes);
        REQUIRE(a.textures[slot].textureVersion == b.textures[slot].textureVersion);
    }
}

// The draw's states told apart by the low bits of one shadow word the table keys and the build copies into the
// draw's shared constants (the draw's register 0x2780): state 0 is the word as it is.
std::function<void(unsigned)> wordStates(Rig& rig)
{
    const auto base = rig.State()[0x2783];
    return [&rig, base](unsigned state)
    {
        rig.State()[0x2783] = static_cast<std::uint8_t>(base ^ state);
    };
}

// Puts recycled constant files holding stale bytes in the shared pool, as the admissions of earlier draws leave them,
// so a hit that left a byte of its files unwritten would serve it.
void seedStaleConstantFiles(Rig& rig)
{
    for (unsigned i = 0; i < 64; ++i)
    {
        auto recipe = rig.Rebuild();
        std::ranges::fill(recipe.vertexConstants, std::uint8_t(0xA5));
        std::ranges::fill(recipe.pixelConstants, std::uint8_t(0xC3));
        std::shared_ptr<const NativeDrawReplayAdmission> admission;
        std::string                                      error;
        UNSCOPED_INFO("admitting a recipe with stale constants: " + error);
        REQUIRE(TryAdmitNativeDrawReplayRecipe(recipe, admission, error));
    }
}

// A hit hands the worker what the entry's recipe was recorded as, with the constants written from the shadow
// when they differ from the recorded ones: equal field by field, in what is shared and what is owned, for a hit
// on each way, with changed vertex, pixel and clip plane constants, with changed vertex data, and with a changed
// journaled read.
void tableHitBytes(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    Rig        rig(form);
    rig.table->NameFamily(0, form.family);
    const auto select = wordStates(rig);
    const auto vertex = vertexStates(rig);
    seedStaleConstantFiles(rig);

    struct Recorded
    {
        NativeDrawReplayRecipe recipe;
        Bytes                  shadow;
    };

    // The last miss's recipe is what the entry for the draw was recorded from.
    std::map<unsigned, Recorded> recorded;
    // Draws a state until it is served, and compares what it served with the reference for the state.
    const auto serve = [&](unsigned state, unsigned vertexState)
    {
        select(state);
        vertex(vertexState);
        for (unsigned misses = 0;; ++misses)
        {
            REQUIRE(misses <= 3);
            auto out = rig.Draw();
            REQUIRE(out.result == NativeDrawFamilyResult::Built);
            if (out.serve == UiDrawFastTable::Serve::Miss)
            {
                recorded[state * 8 + vertexState] = { out.recipe, rig.State() };
                continue;
            }
            const auto& held = recorded.at(state * 8 + vertexState);
            UNSCOPED_INFO(std::format("state {} vertex state {} after {} misses", state, vertexState, misses));
            requireExactly(out.recipe, servedReference(held.recipe, held.shadow, rig.State()));
            requireSame(out.recipe, rig.Rebuild());
            return out;
        }
    };
    const auto setWord = [&](std::size_t offset, std::uint32_t value)
    {
        const auto old = word(rig.State(), offset);
        put(rig.State(), offset, value);
        return old;
    };

    // Four ways, each recorded and then hit in turn in both directions, so every way serves from every position.
    for (unsigned state = 0; state < kUiDrawFastWays; ++state)
        serve(state, 0);
    for (unsigned round = 0; round < 3; ++round)
        for (unsigned i = 0; i < kUiDrawFastWays; ++i)
            serve(round % 2 ? kUiDrawFastWays - 1 - i : i, 0);
    auto counters = rig.table->Counters(false);
    UNSCOPED_INFO("every way served");
    for (const auto hits : counters.wayHits)
        REQUIRE(hits > 0);
    REQUIRE(counters.entries == kUiDrawFastWays);

    // Changed constants: a word of the vertex file, of the pixel file, and of the clip plane, each on a hit of each way.
    for (unsigned state = 0; state < kUiDrawFastWays; ++state)
        for (const std::size_t offset : { 0x780, 0x1000, 0x1780, 0x2000, 0x257C, 0x2820, 0x282C })
        {
            UNSCOPED_INFO(std::format("state {} constant word {:#x}", state, offset));
            const auto old = setWord(offset, std::bit_cast<std::uint32_t>(7.25F + float(offset)));
            serve(state, 0);
            put(rig.State(), offset, old);
        }
    // Every constant changed at once, then none.
    {
        const auto saved = rig.State();
        for (std::size_t offset = 0x780; offset < 0x2580; offset += 4)
            put(rig.State(), offset, std::bit_cast<std::uint32_t>(float(offset) * 0.5F));
        for (unsigned state = 0; state < kUiDrawFastWays; ++state)
            serve(state, 0);
        rig.State() = saved;
        for (unsigned state = 0; state < kUiDrawFastWays; ++state)
            serve(state, 0);
    }

    // Changed vertex data is another entry's input: the draw misses on its reads and is served again once it is recorded.
    const auto readMisses = rig.table->Counters(false).reads;
    for (unsigned round = 0; round < 2; ++round)
    {
        serve(0, 1);
        serve(0, 1);
    }
    UNSCOPED_INFO("the changed vertex data missed on a journaled read");
    REQUIRE(rig.table->Counters(false).reads > readMisses);
    serve(0, 0);

    // A journaled read that changes and is put back: the draw misses and is served from an entry again.
    const auto changed = rig.table->Counters(false).reads;
    rig.memory.At(kVsResource, true)[form.vsBytes - 1] ^= 0x5A;
    select(0);
    vertex(0);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.table->Counters(false).reads == changed + 1);
    rig.memory.At(kVsResource, true)[form.vsBytes - 1] ^= 0x5A;
    serve(0, 0);
    counters = rig.table->Counters(false);
    UNSCOPED_INFO(std::format("the journal checked {} reads in {} views", counters.journalReads, counters.journalViews));
    REQUIRE(counters.journalReads > 0);
    if (!UiDrawFastGroupReadsEnabled())
        REQUIRE(counters.journalViews == counters.journalReads);
    else if (gBlockViews)
        REQUIRE(counters.journalViews < counters.journalReads);
    else
        REQUIRE(counters.journalViews >= counters.journalReads);
}

// What the table's test hook runs, after a hand-off hit took its constant words.
std::function<void()> gTakenHook;

void runTakenHook()
{
    if (gTakenHook)
        gTakenHook();
}

// With the admission hand-off a way keeps the admission it served and serves it again while the draw's constant
// words are those it was made for: the same object, for hits on each way, and a new one, made from the recipe a hit
// without the hand-off serves, when a word changed. The verify interval's hit is a recipe, a caller that did not arm
// gets one, and a draw the entry does not serve hands nothing over.
void tableAdmission(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard      guard;
    const ModeGuard mode(false, false, true);
    Rig             rig(form);
    rig.table->NameFamily(0, form.family);
    const auto select = wordStates(rig);
    const auto counts = [&]
    {
        const auto counters = rig.table->Counters(false);
        return std::array<std::uint64_t, 3>{ counters.admissionReused, counters.admissionBuilt, counters.admissionRefused };
    };

    // Each way is recorded, and its first hit makes its admission.
    std::array<std::shared_ptr<const NativeDrawReplayAdmission>, 2> held;
    for (unsigned state = 0; state < 2; ++state)
    {
        select(state);
        for (unsigned misses = 0;; ++misses)
        {
            REQUIRE(misses <= 3);
            const auto out = rig.Draw();
            if (out.serve == UiDrawFastTable::Serve::Miss)
            {
                UNSCOPED_INFO("a miss hands no admission over");
                REQUIRE(!out.admission);
                continue;
            }
            REQUIRE(out.serve == UiDrawFastTable::Serve::Hit);
            REQUIRE(out.admission);
            requireSame(out.admission->Recipe(), rig.Rebuild());
            held[state] = out.admission;
            break;
        }
    }
    REQUIRE(held[0] != held[1]);
    UNSCOPED_INFO("two admissions made");
    REQUIRE((counts() == std::array<std::uint64_t, 3>{ 0, 2, 0 }));
    const auto heldBytes = held[0]->Recipe().vertexConstants;

    // Later hits on each way serve the admission the way holds.
    for (unsigned round = 0; round < 2; ++round)
        for (unsigned state = 0; state < 2; ++state)
        {
            select(state);
            const auto out = rig.Draw();
            REQUIRE(out.serve == UiDrawFastTable::Serve::Hit);
            UNSCOPED_INFO(std::format("round {} state {} serves the admission the way holds", round, state));
            REQUIRE(out.admission == held[state]);
        }
    UNSCOPED_INFO("four hits served the held admissions");
    REQUIRE((counts() == std::array<std::uint64_t, 3>{ 4, 2, 0 }));

    // A changed constant word: a new admission with the word written, which the way then holds.
    select(0);
    const auto old = word(rig.State(), 0x1000);
    put(rig.State(), 0x1000, std::bit_cast<std::uint32_t>(3.5F));
    const auto changed = rig.Draw();
    REQUIRE(changed.admission);
    REQUIRE(changed.admission != held[0]);
    requireSame(changed.admission->Recipe(), rig.Rebuild());
    UNSCOPED_INFO("the admission the way held is as it was, and the new one holds the word");
    REQUIRE(held[0]->Recipe().vertexConstants == heldBytes);
    REQUIRE(changed.admission->Recipe().vertexConstants != heldBytes);
    REQUIRE(rig.Draw().admission == changed.admission);
    put(rig.State(), 0x1000, old);
    const auto restored = rig.Draw();
    REQUIRE((restored.admission && restored.admission != changed.admission));
    requireSame(restored.admission->Recipe(), rig.Rebuild());
    REQUIRE(restored.admission->Recipe().vertexConstants == heldBytes);
    REQUIRE((counts() == std::array<std::uint64_t, 3>{ 5, 4, 0 }));
    // The other way kept its own.
    select(1);
    REQUIRE(rig.Draw().admission == held[1]);

    // The verify interval's hit is a recipe in the caller's draw, compared by Judge, and counts none of the three.
    // It serves the recipe of the admission the way holds, so Judge compares what the reuse serves: damage in the
    // held admission is a mismatch.
    {
        SetUiDrawFast(true, 1);
        const auto taken = counts();
        select(0);
        const auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::HitVerify);
        REQUIRE(!out.admission);
        requireSame(out.recipe, rig.Rebuild());
        REQUIRE(counts() == taken);
        auto& damaged = const_cast<NativeDrawReplayRecipe&>(restored.admission->Recipe());
        ++damaged.width;
        const auto bad = rig.Draw();
        REQUIRE(bad.serve == UiDrawFastTable::Serve::HitVerify);
        UNSCOPED_INFO("the verify hit serves the held admission's recipe");
        REQUIRE(bad.recipe.width == damaged.width);
        const auto before = rig.table->Counters(false);
        rig.table->Judge(0, bad.recipe, bad.detail, rig.Rebuild(), bad.detail, true, rig.submission);
        const auto after = rig.table->Counters(false);
        UNSCOPED_INFO("damage in the held admission is counted as a mismatch");
        REQUIRE((after.verified == before.verified + 1 && after.mismatches == before.mismatches + 1));
        --damaged.width;
        SetUiDrawFast(true, 0);
    }

    // A caller that did not arm gets a recipe and no admission, with the counters unmoved.
    {
        gAdmission       = false;
        const auto taken = counts();
        select(0);
        const auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::Hit);
        REQUIRE(!out.admission);
        requireSame(out.recipe, rig.Rebuild());
        REQUIRE(counts() == taken);
        gAdmission = true;
    }

    // A journaled read that changed is a miss, which hands nothing over, and the way serves again once it is back.
    {
        const auto taken = counts();
        select(0);
        rig.memory.At(kVsResource, true)[form.vsBytes - 1] ^= 0x5A;
        const auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
        REQUIRE(!out.admission);
        REQUIRE(counts() == taken);
        rig.memory.At(kVsResource, true)[form.vsBytes - 1] ^= 0x5A;
        const auto back = rig.Draw();
        REQUIRE((back.serve == UiDrawFastTable::Serve::Hit && back.admission));
        requireSame(back.admission->Recipe(), rig.Rebuild());
    }

    // A write to a constant word after the hit took its words: the admission is of the words taken, under their
    // key, so the way never holds the recipe of one state under the key of another. The next draw, which sees the
    // written word, gets an admission of its own.
    {
        select(0);
        put(rig.State(), 0x1000, std::bit_cast<std::uint32_t>(5.25F));
        const auto want = rig.Rebuild();
        gTakenHook      = [&]
        {
            put(rig.State(), 0x1000, std::bit_cast<std::uint32_t>(7.5F));
            gTakenHook = {};
        };
        SetUiHitTakenHookForTest(runTakenHook);
        const auto raced = rig.Draw();
        SetUiHitTakenHookForTest(nullptr);
        REQUIRE((raced.serve == UiDrawFastTable::Serve::Hit && raced.admission));
        UNSCOPED_INFO("the admission is of the words the hit took");
        requireSame(raced.admission->Recipe(), want);
        const auto next = rig.Draw();
        REQUIRE((next.serve == UiDrawFastTable::Serve::Hit && next.admission));
        UNSCOPED_INFO("the draw that sees the written word gets its own admission, with the word");
        REQUIRE(next.admission != raced.admission);
        requireSame(next.admission->Recipe(), rig.Rebuild());
        REQUIRE(next.admission->Recipe().vertexConstants != raced.admission->Recipe().vertexConstants);
        REQUIRE(rig.Draw().admission == next.admission);
    }
}

// A recipe the admission refuses is served as a recipe, as without the hand-off, and counted: nothing is handed
// over, and the way keeps no admission.
void tableAdmissionRefused(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard      guard;
    const ModeGuard mode(false, false, true);
    Rig             rig(form);
    rig.table->NameFamily(0, form.family);
    // A sample count no admission accepts, in the recipe the table keeps.
    rig.family = [inner = rig.family](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        const auto result = inner(submission, draw, detail);
        if (result == NativeDrawFamilyResult::Built)
            draw.sampleCount = 3;
        return result;
    };
    std::string            refusal;
    NativeDrawReplayRecipe probe = rig.Rebuild();
    probe.sampleCount            = 3;
    std::shared_ptr<const NativeDrawReplayAdmission> none;
    UNSCOPED_INFO("the fixture's recipe is one the admission refuses");
    REQUIRE(!TryAdmitNativeDrawReplayRecipe(probe, none, refusal));
    unsigned hits = 0;
    for (unsigned draws = 0; draws < 8; ++draws)
    {
        const auto out = rig.Draw();
        if (out.serve == UiDrawFastTable::Serve::Miss)
            continue;
        ++hits;
        UNSCOPED_INFO("a refused hit hands nothing over and serves the recipe");
        REQUIRE(!out.admission);
        REQUIRE(out.recipe.sampleCount == 3);
        requireSame(out.recipe, probe);
        const auto counters = rig.table->Counters(false);
        REQUIRE((counters.admissionRefused == hits && counters.admissionBuilt == 0 && counters.admissionReused == 0));
    }
    UNSCOPED_INFO("the way served several hits");
    REQUIRE(hits >= 3);
}

// A shape's entries never pass the table's limits: 2048 entries and 1024 shapes, a new shape at either emptying the
// table, a new way at the entry limit replacing its shape's way hit longest ago, and no shape holding no entry.
bool noSplitCounts(const UiHitSplitCounts& counts)
{
    return counts.staged == 0 && counts.verify == 0 && counts.armed == 0 && counts.mode == 0 && counts.failed == 0 && counts.compared == 0 && counts.mismatched == 0 &&
           counts.checkFailed == 0 && counts.words == 0 && counts.wordMismatched == 0;
}

// The constant words a hit refreshes, changed one at a time: each draw is a hit equal to the families' build.
// Returns the hits drawn.
std::uint64_t changedConstantHits(Rig& rig)
{
    std::uint64_t hits = 0;
    for (const std::size_t offset : { 0x780, 0x1000, 0x2000, 0x257C, 0x2820, 0x282C })
    {
        UNSCOPED_INFO(std::format("constant word {:#x}", offset));
        const auto old = word(rig.State(), offset);
        put(rig.State(), offset, std::bit_cast<std::uint32_t>(5.75F + float(offset)));
        const auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::Hit);
        requireSame(out.recipe, rig.Rebuild());
        put(rig.State(), offset, old);
        ++hits;
    }
    return hits;
}

// With native_ui_hit_split, a hit on a thread whose hit mode is on is captured for the worker, whose recipe is the
// families' build; with the option off nothing is captured or counted. The verify interval's hit, an armed hit and a
// hit on a thread whose hit mode is not on are served inline, each counted.
void tableSplit(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    {
        const SplitGuard split(false, false);
        Rig              rig(form);
        sightings(rig);
        changedConstantHits(rig);
        UNSCOPED_INFO("with the option off a hit is served inline and nothing is counted");
        REQUIRE(noSplitCounts(TakeUiHitSplitCounts()));
    }
    {
        const SplitGuard split(true, false);
        Rig              rig(form);
        sightings(rig);
        const auto hits   = 1 + changedConstantHits(rig);
        const auto counts = TakeUiHitSplitCounts();
        UNSCOPED_INFO("every hit was captured for the worker");
        REQUIRE((counts.staged == hits && counts.verify == 0 && counts.armed == 0 && counts.mode == 0 && counts.failed == 0 && counts.compared == 0));
    }
    {
        const SplitGuard split(true, false, false);
        Rig              rig(form);
        sightings(rig);
        const auto counts = TakeUiHitSplitCounts();
        UNSCOPED_INFO("a hit on a thread whose hit mode is not on is served inline");
        REQUIRE((counts.staged == 0 && counts.mode == 1));
    }
    {
        const ModeGuard  mode(false, false, true);
        const SplitGuard split(true, false);
        Rig              rig(form);
        sightings(rig);
        const auto counts = TakeUiHitSplitCounts();
        UNSCOPED_INFO("an armed hit hands its admission over inline");
        REQUIRE((counts.staged == 0 && counts.armed == 1));
    }
    {
        const TableGuard verify(true, 1);
        const SplitGuard split(true, false);
        Rig              rig(form);
        REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
        REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
        const auto served = rig.Draw();
        REQUIRE(served.serve == UiDrawFastTable::Serve::HitVerify);
        requireSame(served.recipe, rig.Rebuild());
        const auto counts = TakeUiHitSplitCounts();
        UNSCOPED_INFO("the verify interval's hit is served inline for the comparison");
        REQUIRE((counts.staged == 0 && counts.verify == 1));
    }
}

// A hit captured for the worker holds what the worker needs: the table dropping its entries and the guest rewriting
// the shadow after the capture leave the worker's recipe and admission those of the hit the lookup validated.
void tableSplitIndependence(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard       guard;
    const SplitGuard split(true, false);
    Rig              rig(form);
    sightings(rig);
    put(rig.State(), 0x1000, std::bit_cast<std::uint32_t>(9.5F));
    put(rig.State(), 0x2824, std::bit_cast<std::uint32_t>(-2.25F));
    const auto                     want = rig.Rebuild();
    NativeDrawReplayRecipe         draw;
    std::string                    detail;
    std::size_t                    claimer = 0;
    UiDrawFastTable::Recording     recording;
    std::unique_ptr<NativeDrawHit> hit;
    {
        const HitModeScope hitMode(true);
        REQUIRE(rig.table->Lookup(rig.submission, 1, draw, detail, claimer, recording) == UiDrawFastTable::Serve::Hit);
        hit = TakeNativeDrawHit();
        ResolveUiHitStage(true);
    }
    REQUIRE(hit);
    rig.table.reset();
    std::ranges::fill(rig.State(), std::uint8_t(0xEE));
    NativeDrawReplayRecipe got;
    std::string            gotDetail;
    FinishHit(hit->block, got, gotDetail);
    UNSCOPED_INFO("the worker's recipe is the validated hit's");
    requireSame(got, want);
    REQUIRE(gotDetail == detail);
    std::shared_ptr<const NativeDrawReplayAdmission> admission;
    std::shared_ptr<const NativeDrawReplayRecipe>    refused;
    std::string                                      admitDetail, error;
    UNSCOPED_INFO("the worker admits it: " + error);
    REQUIRE(AdmitHit(hit->block, admitDetail, nullptr, admission, refused, error));
    REQUIRE(admission);
    requireSame(admission->Recipe(), want);
    ReleaseNativeDrawHit(std::move(hit));
}

// With native_ui_hit_split_compare, every hit is served inline, with or without the split, and checked against the
// recipe and lean admission the worker would make; the fixture's hits count no mismatch, and a check whose served
// recipe differs counts one.
void tableSplitCompare(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    for (const bool split : { false, true })
    {
        const SplitGuard compare(split, true);
        Rig              rig(form);
        sightings(rig);
        const auto hits   = 1 + changedConstantHits(rig);
        auto       counts = TakeUiHitSplitCounts();
        UNSCOPED_INFO(std::format("every hit was served inline and checked: compared {} mismatched {}", counts.compared, counts.mismatched));
        REQUIRE((counts.staged == 0 && counts.compared == hits && counts.mismatched == 0 && counts.failed == 0 && counts.checkFailed == 0));
        SetUiHitSplitPerturbForTest(true);
        const auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::Hit);
        requireSame(out.recipe, rig.Rebuild());
        SetUiHitSplitPerturbForTest(false);
        counts = TakeUiHitSplitCounts();
        UNSCOPED_INFO("a served recipe that differs is counted");
        REQUIRE((counts.compared == 1 && counts.mismatched == 1 && counts.checkFailed == 0));
        SetUiHitSplitPerturbForTest(false, true);
        REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Hit);
        SetUiHitSplitPerturbForTest(false);
        counts = TakeUiHitSplitCounts();
        UNSCOPED_INFO("a check that throws is a failed check, not a match");
        REQUIRE((counts.compared == 1 && counts.mismatched == 0 && counts.checkFailed == 1));
    }
}

void tableCaps()
{
    TableGuard         guard;
    const auto         form = panelForm();
    Rig                rig(form);
    const auto         vertices = rig.memory.At(kVertices, false);
    constexpr unsigned kShapes  = 515;
    for (unsigned shape = 0; shape < kShapes; ++shape)
        rig.memory.Add(0x71000000 + 0x10000 * shape, false, vertices);
    const auto submissionOf = [&](unsigned shape)
    {
        auto submission         = rig.submission;
        submission.arguments[7] = 0x71000000 + 0x10000 * shape;
        return submission;
    };
    // Draws one state of a shape until its entry is recorded.
    const auto record = [&](unsigned shape, unsigned state)
    {
        auto& bytes       = rig.memory.At(0x71000000 + 0x10000 * shape, false);
        bytes[3]          = static_cast<std::uint8_t>(vertices[3] ^ state);
        const auto before = rig.table->Counters(false).admitted;
        for (unsigned draws = 0; rig.table->Counters(false).admitted == before; ++draws)
        {
            REQUIRE(draws < 4);
            const auto out = tableDraw(*rig.table, rig.family, submissionOf(shape));
            UNSCOPED_INFO(std::format("shape {} state {} builds: {}", shape, state, out.detail));
            REQUIRE(out.result == NativeDrawFamilyResult::Built);
        }
    };
    const auto limits = [&]
    {
        const auto counters = rig.table->Counters(false);
        REQUIRE(counters.entries <= 2048);
        REQUIRE(counters.shapes <= 1024);
        REQUIRE(counters.shapes <= counters.entries);
        return counters;
    };
    // 511 shapes of four ways, one of three and one of one: the table holds 2048 entries.
    for (unsigned shape = 0; shape < 511; ++shape)
    {
        for (unsigned state = 0; state < kUiDrawFastWays; ++state)
            record(shape, state);
        limits();
    }
    for (unsigned state = 0; state < 3; ++state)
        record(511, state);
    record(512, 0);
    auto counters = limits();
    REQUIRE((counters.entries == 2048 && counters.shapes == 513 && counters.replaced == 0 && counters.clears == 0));
    // A new way for the shape that has three, at the entry limit, replaces one of its own.
    record(511, 3);
    counters = limits();
    UNSCOPED_INFO("the way replaced at the entry limit was the shape's own");
    REQUIRE((counters.entries == 2048 && counters.shapes == 513 && counters.replaced == 1 && counters.clears == 0));
    // A new shape at the entry limit empties the table.
    record(513, 0);
    counters = limits();
    REQUIRE((counters.entries == 1 && counters.shapes == 1 && counters.clears == 1));
}

// A shape past 1024 empties the table.
void tableShapeCap()
{
    TableGuard         guard;
    const auto         form = panelForm();
    Rig                rig(form);
    const auto         vertices = rig.memory.At(kVertices, false);
    constexpr unsigned kShapes  = 1026;
    for (unsigned shape = 0; shape < kShapes; ++shape)
        rig.memory.Add(0x71000000 + 0x10000 * shape, false, vertices);
    for (unsigned shape = 0; shape < kShapes; ++shape)
    {
        auto submission         = rig.submission;
        submission.arguments[7] = 0x71000000 + 0x10000 * shape;
        for (unsigned draw = 0; draw < 2; ++draw)
            REQUIRE(tableDraw(*rig.table, rig.family, submission).result == NativeDrawFamilyResult::Built);
        const auto counters = rig.table->Counters(false);
        REQUIRE((counters.shapes <= 1024 && counters.entries <= 1024 && counters.shapes == counters.entries));
        if (shape == 1023)
            REQUIRE((counters.shapes == 1024 && counters.clears == 0));
        if (shape == 1024)
            REQUIRE((counters.shapes == 1 && counters.clears == 1));
    }
}

// A shape's misses count from none once its recording is filed, whatever missed while it was recorded: the
// first miss after it starts no recording and the second does.
void tableStrikes(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    Rig        rig(form);
    const auto select = wordStates(rig);
    select(0);
    sightings(rig);
    const auto lookup = [&](UiDrawFastTable::Recording& recording)
    {
        NativeDrawReplayRecipe recipe;
        std::string            detail;
        std::size_t            claimer = 0;
        return rig.table->Lookup(rig.submission, 1, recipe, detail, claimer, recording);
    };
    select(1);
    {
        // The first miss of a shape that has an entry that hit is a strike, the second starts a recording.
        UiDrawFastTable::Recording first;
        REQUIRE(lookup(first) == UiDrawFastTable::Serve::Miss);
        REQUIRE(!first);
    }
    UiDrawFastTable::Recording recording;
    REQUIRE(lookup(recording) == UiDrawFastTable::Serve::Miss);
    REQUIRE(bool(recording));
    {
        // Another draw of the shape misses while the recording is made: a strike, no second recording.
        select(2);
        UiDrawFastTable::Recording during;
        REQUIRE(lookup(during) == UiDrawFastTable::Serve::Miss);
        REQUIRE(!during);
    }
    select(1);
    NativeDrawReplayRecipe recipe;
    std::string            detail;
    REQUIRE(rig.family(rig.submission, recipe, detail) == NativeDrawFamilyResult::Built);
    rig.table->Finish(recording, rig.submission, 1, true, std::optional<std::size_t>(0), recipe, detail);
    REQUIRE(rig.table->Counters(false).admitted == 2);

    select(2);
    {
        UiDrawFastTable::Recording first;
        REQUIRE(lookup(first) == UiDrawFastTable::Serve::Miss);
        UNSCOPED_INFO("the strike taken while the recording was made did not carry over");
        REQUIRE(!first);
    }
    UiDrawFastTable::Recording second;
    REQUIRE(lookup(second) == UiDrawFastTable::Serve::Miss);
    REQUIRE(bool(second));
}

// The state-word classifier counts the words of a state miss: a draw that a later way serves, or that misses for
// another reason, counts none.
void tableClassifier(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    SetUiDrawFastClassify(true);
    Rig        rig(form);
    const auto select = wordStates(rig);
    const auto vertex = vertexStates(rig);
    select(0);
    sightings(rig);
    select(1);
    for (unsigned misses = 0; rig.Draw().serve == UiDrawFastTable::Serve::Miss;)
        REQUIRE(++misses <= 3);
    // The ways now: state 1 first, then state 0.
    static_cast<void>(rig.table->Counters(true));
    select(0);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Hit);
    auto counters = rig.table->Counters(false);
    UNSCOPED_INFO("the first way's differing word is not counted when the second way serves");
    REQUIRE((counters.wayHits[1] == 1 && counters.state == 0 && counters.stateWords.empty()));

    // No way holds state 2: the miss is a state miss, counted once in the word that differs in the first way.
    select(2);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    counters = rig.table->Counters(false);
    REQUIRE(counters.state == 1);
    REQUIRE(counters.stateWords.find("0x2780:1") != std::string::npos);

    // The first way differs in its words and the second in a journaled read: a reads miss, no word counted.
    static_cast<void>(rig.table->Counters(true));
    select(0);
    vertex(1);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    counters = rig.table->Counters(false);
    UNSCOPED_INFO("a miss on a read counts no state word");
    REQUIRE((counters.reads == 1 && counters.state == 0 && counters.stateWords.empty()));
}

// Draws the families refuse or do not claim are never served.
void tableNeverServesRefused(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    {
        Rig rig(form, false, { .pair = false });
        for (unsigned i = 0; i < 5; ++i)
        {
            const auto out = rig.Draw();
            REQUIRE((out.serve == UiDrawFastTable::Serve::Miss && out.result == NativeDrawFamilyResult::Refused));
        }
        const auto counters = rig.table->Counters(false);
        REQUIRE((counters.hits == 0 && counters.admitted == 0 && counters.entries == 0));
    }
    Rig rig(form);
    rig.submission.caller = 0x12345678;
    for (unsigned i = 0; i < 5; ++i)
    {
        const auto out = rig.Draw();
        REQUIRE((out.serve == UiDrawFastTable::Serve::Miss && out.result == NativeDrawFamilyResult::NotMine));
    }
    REQUIRE((rig.table->Counters(false).hits == 0 && rig.table->Counters(false).admitted == 0));
}

struct PatchGuard
{
    PatchGuard(bool serve, bool compare)
    {
        SetUiStatePatch(serve, compare);
    }

    ~PatchGuard()
    {
        SetUiStatePatch(false, false);
    }

    PatchGuard(const PatchGuard&)            = delete;
    PatchGuard& operator=(const PatchGuard&) = delete;
};

// A rederive whose draw is the families' with another width, for compare mode to catch.
struct WrongRederive final : UiStateRederive
{
    std::function<NativeDrawReplayRecipe()> rebuild;
    ShadowReadSet                           fixed;

    const ShadowReadSet& Fixed() const noexcept override
    {
        return fixed;
    }

    bool Build(std::vector<std::uint8_t>&, NativeDrawReplayRecipe& draw, std::string& detail) const override
    {
        draw = rebuild();
        ++draw.width;
        detail.clear();
        return true;
    }
};

// native_ui_state_patch: a GFx state miss is served from the way's rederive, equal to what the families build for
// the new state, and filed as a way as a recorded draw would be; a miss whose fixed words or journaled reads changed
// is built by the families. Compare mode serves the families' draw and counts a rederive that differs; with the
// options off no rederive is made.
void tableStatePatch(const Form& form)
{
    UNSCOPED_INFO("form " + form.family);
    TableGuard guard;
    for (const bool split : { false, true })
    {
        UNSCOPED_INFO(std::format("serve, hit split {}", split));
        const SplitGuard splitMode(split, false, split);
        const PatchGuard patch(true, false);
        Rig              rig(form);
        const auto       select = wordStates(rig);
        select(0);
        sightings(rig);
        const auto drawState = [&](unsigned state)
        {
            select(state);
            const auto out = rig.Draw();
            REQUIRE(out.result == NativeDrawFamilyResult::Built);
            requireSame(out.recipe, rig.Rebuild());
            return out.serve;
        };
        REQUIRE(drawState(1) == UiDrawFastTable::Serve::Patched);
        auto counters = rig.table->Counters(false);
        REQUIRE((counters.patchServed == 1 && counters.state == 0 && counters.patchFiled == 0 && counters.patchRefused == 0));
        UNSCOPED_INFO("the shape's second miss files the rederived draw as a way, which then hits");
        REQUIRE(drawState(1) == UiDrawFastTable::Serve::Patched);
        REQUIRE(rig.table->Counters(false).patchFiled == 1);
        REQUIRE(drawState(1) == UiDrawFastTable::Serve::Hit);
        REQUIRE(drawState(0) == UiDrawFastTable::Serve::Hit);
        REQUIRE(drawState(2) == UiDrawFastTable::Serve::Patched);

        UNSCOPED_INFO("a changed program object is a word the rederive holds fixed");
        select(3);
        const auto before = rig.table->Counters(false);
        rig.State()[0x3198 + 3] ^= 1;
        REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
        rig.State()[0x3198 + 3] ^= 1;
        counters = rig.table->Counters(false);
        REQUIRE((counters.state == before.state + 1 && counters.patchServed == before.patchServed));

        UNSCOPED_INFO("a changed journaled read");
        rig.memory.At(kVertices, false)[1] ^= 0x5A;
        const auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
        REQUIRE(out.result == NativeDrawFamilyResult::Built);
        requireSame(out.recipe, rig.Rebuild());
        rig.memory.At(kVertices, false)[1] ^= 0x5A;
        counters = rig.table->Counters(false);
        REQUIRE((counters.state == before.state + 2 && counters.patchServed == before.patchServed));
        REQUIRE(counters.Format().find("patch_served=") != std::string::npos);
    }
    {
        UNSCOPED_INFO("a program object rebound while the reads are checked is refused, and nothing is filed");
        const PatchGuard patch(true, false);
        Rig              rig(form);
        const auto       select = wordStates(rig);
        select(0);
        sightings(rig);
        select(1);
        bool rebound = false;
        rig.onView   = [&](std::uint64_t address)
        {
            if (!rebound && address != kG)
            {
                rebound = true;
                rig.State()[0x3198 + 3] ^= 1;
            }
        };
        const auto out = rig.Draw();
        rig.onView     = nullptr;
        rig.State()[0x3198 + 3] ^= 1;
        REQUIRE(rebound);
        REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
        const auto counters = rig.table->Counters(false);
        REQUIRE((counters.patchServed == 0 && counters.patchFiled == 0 && counters.admitted == 1));
    }
    {
        UNSCOPED_INFO("compare");
        const PatchGuard patch(false, true);
        Rig              rig(form);
        const auto       select = wordStates(rig);
        select(0);
        sightings(rig);
        select(1);
        auto out = rig.Draw();
        REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
        requireSame(out.recipe, rig.Rebuild());
        auto counters = rig.table->Counters(false);
        REQUIRE((counters.patchCompared == 1 && counters.patchMismatch == 0 && counters.patchServed == 0 && counters.state == 1));

        // A family that offers a rederive whose draw differs: its next recorded way holds it.
        const NativeDrawFamily wrong = [&](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
        {
            const auto result = rig.family(submission, draw, detail);
            if (result == NativeDrawFamilyResult::Built && UiStateRederiveWanted())
            {
                auto rederive     = std::make_shared<WrongRederive>();
                rederive->rebuild = [&]
                {
                    return rig.Rebuild();
                };
                OfferUiStateRederive(std::move(rederive));
            }
            return result;
        };
        out = tableDraw(*rig.table, wrong, rig.submission);
        REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
        counters = rig.table->Counters(false);
        REQUIRE((counters.admitted == 2 && counters.patchCompared == 2 && counters.patchMismatch == 0));
        select(2);
        out = tableDraw(*rig.table, wrong, rig.submission);
        REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
        requireSame(out.recipe, rig.Rebuild());
        counters = rig.table->Counters(false);
        UNSCOPED_INFO("the differing rederive is counted, with its cause");
        REQUIRE((counters.patchCompared == 3 && counters.patchMismatch == 1));
        REQUIRE(std::ranges::any_of(counters.causes, [](const std::string& cause)
                                    {
                                        return cause.find("state patch") != std::string::npos;
                                    }));
    }
    {
        UNSCOPED_INFO("off");
        Rig        rig(form);
        const auto select = wordStates(rig);
        select(0);
        sightings(rig);
        select(1);
        REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
        const auto counters = rig.table->Counters(false);
        REQUIRE((counters.state == 1 && counters.patchServed == 0 && counters.patchCompared == 0 && counters.patchRefused == 0));
        REQUIRE(counters.Format().find("patch_") == std::string::npos);
    }
}

// A draw whose geometry lies in the device shadow or in a shader object's header cannot be told from the reads of those:
// it is built and never kept.
void tableRefusesAliasedGeometry()
{
    TableGuard guard;
    const auto form  = panelForm();
    const auto never = [&](const char* name, std::uint32_t pointer, std::uint32_t vertices)
    {
        UNSCOPED_INFO(name);
        Rig rig(form);
        rig.submission.arguments[7] = pointer;
        rig.submission.arguments[3] = vertices;
        for (unsigned i = 0; i < 5; ++i)
        {
            const auto out = rig.Draw();
            UNSCOPED_INFO(std::string(name) + ": " + out.detail);
            REQUIRE((out.serve == UiDrawFastTable::Serve::Miss && out.result == NativeDrawFamilyResult::Built));
        }
        const auto counters = rig.table->Counters(false);
        REQUIRE((counters.hits == 0 && counters.admitted == 0 && counters.refused >= 1));
    };
    // Vertices that are exactly the device shadow's bytes, and a few that start in it.
    never("vertices read as the whole device shadow", kG, 0x3500 / form.stride);
    never("vertices inside the device shadow", kG, 4);
    // Vertices that are exactly the vertex shader object's header, and a few that start in it.
    never("vertices read as the whole vertex object header", kVs, 912 / form.stride);
    never("vertices inside the vertex object header", kVs + 16, 4);
    never("vertices inside the pixel object header", kPs, 8);
}

// A range the mirror did not hold when the entry was made and holds now is not served from the entry.
void tableMirrorAppears()
{
    TableGuard guard;
    Rig        rig(labelForm(), true);
    rig.mirrorOn = false;
    sightings(rig);
    const auto cached = rig.Draw();
    REQUIRE(cached.serve == UiDrawFastTable::Serve::Hit);
    rig.mirrorOn    = true;
    rig.mirrorBytes = Bytes(rig.memory.At(textureAddress(rig.form.fetch), true));
    (*rig.mirrorBytes)[3] ^= 0x5A;
    const auto before = rig.table->Counters(false).stamp;
    const auto out    = rig.Draw();
    REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.table->Counters(false).stamp == before + 1);
    UNSCOPED_INFO("the draw is built from the mirror's bytes, not the entry's");
    REQUIRE(NativeRecipeDifference(out.recipe, cached.recipe));
}

// Entries made for one composition are not served to another.
void tableComposition()
{
    TableGuard guard;
    Rig        rig(panelForm());
    rig.table->Bind({ 1, 2 });
    sightings(rig);
    rig.table->Bind({ 1, 2 });
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Hit);
    rig.table->Bind({ 2, 1 });
    REQUIRE(rig.table->Counters(false).entries == 0);
    const auto noEntry = rig.table->Counters(false).noEntry;
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.table->Counters(false).noEntry == noEntry + 1);
}

// A GFx form whose texture is small enough for the table to keep and compare.
Form smallGfxForm()
{
    auto form  = gfxFormAt(1);
    form.fetch = descriptor(6, 2, true, 2, 0x000B3, 32, 32, { 2, 1, 0, 3 });
    return form;
}

// A texture the mirror does not hold and that is larger than the table keeps leaves the draw to the
// families; the mirror's stamp serves it, and a changed stamp misses.
void tableLargeTexture()
{
    TableGuard guard;
    const auto form = gfxFormAt(0);
    {
        Rig rig(form);
        for (unsigned i = 0; i < 5; ++i)
            REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
        const auto counters = rig.table->Counters(false);
        REQUIRE((counters.hits == 0 && counters.admitted == 0 && counters.refused >= 1));
    }
    Rig rig(form, true);
    sightings(rig);
    rig.mirror->fetch_add(1);
    const auto out = rig.Draw();
    REQUIRE(out.serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.table->Counters(false).stamp == 1);
    requireSame(out.recipe, rig.Rebuild());
    // The stale entry is replaced by the next draw that records, and the one after it is served.
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Miss);
    REQUIRE(rig.table->Counters(false).admitted == 2);
    REQUIRE(rig.Draw().serve == UiDrawFastTable::Serve::Hit);
}

// The UI texture cache keeps several decodes by fetch and source bytes, evicts the least recently
// used, and keeps the last one alone with the switch off.
void textureCache()
{
    TableGuard guard;
    const auto a = textureBytes(kLabelFetch, 0), b = textureBytes(kLabelFetch, 1);
    auto       c = a;
    c[9] ^= 0x5A;
    std::string error;
    const auto  decode = [&](LabelTextureCache& cache, const Bytes& bytes)
    {
        NativeDrawReplayTexture texture;
        const bool              decoded = cache.Decode(kLabelFetch, bytes, texture, error);
        UNSCOPED_INFO("decode: " + error);
        REQUIRE(decoded);
        REQUIRE(texture.textureVersion);
        return texture.textureVersion;
    };
    LabelTextureCache cache(2);
    const auto        first = decode(cache, a);
    REQUIRE(decode(cache, a) == first);
    const auto second = decode(cache, b);
    REQUIRE(second != first);
    UNSCOPED_INFO("both held");
    REQUIRE((decode(cache, a) == first && decode(cache, b) == second));
    UNSCOPED_INFO("a byte changed decodes again, and the least recently used goes");
    const auto changed = decode(cache, c);
    REQUIRE((changed != first && changed != second));
    REQUIRE(decode(cache, b) == second);
    REQUIRE(decode(cache, a) != first);

    UNSCOPED_INFO("a shared buffer of equal bytes shares the entry without a compare");
    LabelTextureCache       shared(2);
    const auto              buffer = std::make_shared<const Bytes>(a);
    const auto              bytes  = GuestBytes::Shared(buffer);
    NativeDrawReplayTexture one, two, three;
    REQUIRE(shared.DecodeShared(kLabelFetch, bytes, {}, one, error));
    REQUIRE(shared.DecodeShared(kLabelFetch, bytes, {}, two, error));
    REQUIRE(one.textureVersion == two.textureVersion);
    REQUIRE(shared.DecodeShared(kLabelFetch, GuestBytes::Shared(std::make_shared<const Bytes>(a)), {}, three, error));
    REQUIRE(one.textureVersion == three.textureVersion);

    UNSCOPED_INFO("with two entries of one fetch a shared buffer answers by identity and the other by bytes");
    LabelTextureCache       pair(4);
    NativeDrawReplayTexture pairA, pairB, got;
    REQUIRE(pair.Decode(kLabelFetch, a, pairA, error));
    REQUIRE(pair.Decode(kLabelFetch, b, pairB, error));
    REQUIRE(pairA.textureVersion != pairB.textureVersion);
    const auto before  = LabelTextureCacheCountersSnapshot();
    const auto bufferB = GuestBytes::Shared(std::make_shared<const Bytes>(b));
    REQUIRE(pair.DecodeShared(kLabelFetch, bufferB, {}, got, error));
    REQUIRE(got.textureVersion == pairB.textureVersion);
    REQUIRE(pair.DecodeShared(kLabelFetch, bufferB, {}, got, error));
    REQUIRE(got.textureVersion == pairB.textureVersion);
    const auto bufferA = GuestBytes::Shared(std::make_shared<const Bytes>(a));
    REQUIRE(pair.DecodeShared(kLabelFetch, bufferA, {}, got, error));
    REQUIRE(got.textureVersion == pairA.textureVersion);
    REQUIRE(pair.DecodeShared(kLabelFetch, bufferB, {}, got, error));
    REQUIRE(got.textureVersion == pairB.textureVersion);
    const auto after = LabelTextureCacheCountersSnapshot();
    REQUIRE(after.identityHits - before.identityHits == 2);
    REQUIRE(after.compareHits - before.compareHits == 2);
    UNSCOPED_INFO("changed bytes in an unshared buffer decode fresh beside the held entries");
    REQUIRE(pair.DecodeShared(kLabelFetch, GuestBytes(c), {}, got, error));
    REQUIRE((got.textureVersion != pairA.textureVersion && got.textureVersion != pairB.textureVersion));
    REQUIRE(pair.DecodeShared(kLabelFetch, bufferA, {}, got, error));
    REQUIRE(got.textureVersion == pairA.textureVersion);

    UNSCOPED_INFO("the switch off keeps the last decode alone");
    LabelTextureCache turnedOff(8);
    const auto        heldA = decode(turnedOff, a);
    const auto        heldB = decode(turnedOff, b);
    SetUiDrawFast(false, 0);
    UNSCOPED_INFO("entries made while it was on do not answer once it is off, as in a one-entry cache");
    REQUIRE(decode(turnedOff, a) != heldA);
    REQUIRE(decode(turnedOff, a) != heldB);
    SetUiDrawFast(true, 0);
    SetUiTextureCacheRoute(true);
    UNSCOPED_INFO("the texture cache's own switch off keeps the last decode alone while the table stays on");
    SetUiTextureCacheRoute(false);
    LabelTextureCache routeOff(8);
    const auto        keptRoute = decode(routeOff, a);
    REQUIRE(decode(routeOff, a) == keptRoute);
    decode(routeOff, b);
    REQUIRE(decode(routeOff, a) != keptRoute);
    REQUIRE(UiDrawFastEnabled());
    SetUiTextureCacheRoute(true);
    SetUiDrawFast(false, 0);
    LabelTextureCache off(8);
    const auto        kept = decode(off, a);
    REQUIRE(decode(off, a) == kept);
    decode(off, b);
    REQUIRE(decode(off, a) != kept);
}

} // namespace

TEST_CASE("corpus_families_panel", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  const auto form = panelForm();
                  builds(form, 2);
                  staleIdentity(form);
                  errorOrder(form, breakPrimitive, "adapter_unsupported_indexed_up_tuple", true);
                  layoutMismatch(form, 1, kShort2, "adapter_recipe_rejected: panel_vertex_fetch_layout");
                  buildsWithInputs(form);
                  staleLinkage(form);
                  exactOffsets(form);
                  wrongPairs(form);
                  unlistedPair(form);
              });
}

TEST_CASE("corpus_families_label", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  const auto form = labelForm();
                  builds(form, 3);
                  staleIdentity(form);
                  errorOrder(form, breakPrimitive, "label_unsupported_nonindexed_up_tuple", true);
                  biasGuard(form);
                  layoutMismatch(form, 2, kShort2, "label_vertex_fetch_layout");
                  buildsWithInputs(form);
                  staleLinkage(form);
                  exactOffsets(form);
                  wrongPairs(form);
                  offscreen();
                  unlistedPair(form);
              });
}

TEST_CASE("corpus_families_gfx", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  for (std::size_t pair = 0; pair < 5; ++pair)
                  {
                      const auto form = gfxFormAt(pair);
                      builds(form, std::uint32_t(form.elements.size()));
                      staleIdentity(form);
                      errorOrder(form, breakPrimitive, "gfx_unsupported_indexed_up_tuple", false);
                      layoutMismatch(form, form.elements.size() - 1, form.elements.back().type == kShort2 ? kBytes : kShort2, "gfx_vertex_fetch_layout");
                      for (std::uint32_t slot = 0; slot < form.textures; ++slot)
                          biasGuard(form, slot);
                      unlistedPair(form);
                      buildsWithInputs(form);
                      staleLinkage(form);
                      wrongPairs(form);
                      if (form.elements.size() > 1)
                          exactOffsets(form);
                      if (form.elements.size() > 1)
                          offsetBeforeTuple(form);
                  }
              });
}

TEST_CASE("corpus_families_admission", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks(admission);
}

TEST_CASE("corpus_families_pixel_interface", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    pixelInterfaceRead();
}

TEST_CASE("corpus_families_pixel_interface_extent", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    shortPixelMetadata();
}

TEST_CASE("corpus_families_ui_table", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  for (const auto& form : { panelForm(), labelForm(), smallGfxForm(), gfxPlainForm() })
                  {
                      // The checks of an entry's reads one view each, grouped by 4 KiB block over views that serve a
                      // whole block, and grouped over views that serve only what a region holds; and, each way, a hit that
                      // hands the caller an admission in place of a recipe.
                      for (const auto& [group, blocks, admission] : { std::tuple{ false, false, false }, std::tuple{ true, false, false }, std::tuple{ true, true, false }, std::tuple{ false, false, true }, std::tuple{ true, true, true } })
                      {
                          const ModeGuard mode(group, blocks, admission);
                          tableHits(form);
                          tableRefreshes(form);
                          tableCopyWords(form);
                          tableVerify(form);
                          tableWays(form);
                          tableWaysVerify(form);
                          tableHitBytes(form);
                      }
                      // The same fixtures with hits captured for the worker and finished from their blocks, and
                      // with every hit served inline and checked against the worker's result.
                      for (const auto& [split, compare] : { std::pair{ true, false }, std::pair{ false, true } })
                          for (const auto& [group, blocks, admission] : { std::tuple{ false, false, false }, std::tuple{ true, true, false }, std::tuple{ false, false, true } })
                          {
                              const SplitGuard splitMode(split, compare);
                              const ModeGuard  mode(group, blocks, admission);
                              tableHits(form);
                              tableRefreshes(form);
                              tableCopyWords(form);
                              tableVerify(form);
                              tableWays(form);
                              tableWaysVerify(form);
                              tableHitBytes(form);
                              const auto counts = TakeUiHitSplitCounts();
                              UNSCOPED_INFO(std::format("split {} compare {} admission {}: staged {} compared {} mismatched {} failed {}", split, compare, admission, counts.staged, counts.compared, counts.mismatched, counts.failed));
                              REQUIRE((counts.mismatched == 0 && counts.failed == 0 && counts.checkFailed == 0));
                              REQUIRE((split && !admission ? counts.staged > 0 : counts.staged == 0));
                              REQUIRE((compare && !admission ? counts.compared > 0 : counts.compared == 0));
                          }
                      tableSplit(form);
                      tableSplitIndependence(form);
                      tableSplitCompare(form);
                      tableAdmission(form);
                      tableAdmissionRefused(form);
                      tableOff(form);
                      tableRoute(form);
                      tableWaysOff(form);
                      tableStrikes(form);
                      tableClassifier(form);
                      tableNeverServesRefused(form);
                      if (form.family == "gfx")
                          tableStatePatch(form);
                  }
                  tableLargeTexture();
                  tableRefusesAliasedGeometry();
                  tableMirrorAppears();
                  tableComposition();
              });
}

TEST_CASE("corpus_families_ui_table_caps", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  tableCaps();
                  tableShapeCap();
              });
}

TEST_CASE("corpus_families_ui_table_unkeyed_words", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  for (const auto& form : { panelForm(), labelForm(), smallGfxForm(), gfxPlainForm() })
                      tableUnkeyedWords(form);
              });
}

TEST_CASE("corpus_families_ui_texture_cache", "[ctest][corpus-families][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    textureCache();
}
