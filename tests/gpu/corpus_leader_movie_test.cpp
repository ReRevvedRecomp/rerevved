// The leader model, the leader band and the intro movie quad served from a
// corpus pack. Every shader word, vertex, literal and texel here is synthetic:
// the movie's real pixel words are pinned by digest, so each test names the
// digest of its own words and the registered admissions are checked only
// against the real digests.
#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/d3d12/native_texture_upload.h"
#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/leader_draw_adapter.h"
#include "gpu/guest_d3d/movie_draw_adapter.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/scene_mesh_draw_adapter.h"
#include "gpu/guest_d3d/shadow_reads.h"
#include "leader_rebind_probe.hpp"
#include "logging_scope.hpp"
#include "native_corpus_fixture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <rex/graphics/xenos.h>

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

namespace xenos = rex::graphics::xenos;
using Bytes     = std::vector<std::uint8_t>;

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
constexpr std::uint32_t kMovieVertexAddress = 0x50008000;
// Physical: VS and PS resource bases (literal values at +kLiteralOffset), indices, vertices and the texture spans.
constexpr std::uint32_t kVsResource = 0x00100000, kPsResource = 0x00200000, kIndices = 0x00300000, kVertices = 0x00400000;
constexpr std::uint32_t kFlat = 0x01000000, kFlatMips = 0x01100000, kCube = 0x01200000, kCubeMips = 0x01300000, kDetail = 0x01400000;
constexpr std::uint32_t kLiteralOffset = 0x400, kAlphaReference = 0x3F000000, kLeaderVertexCount = 8, kLeaderIndexCount = 12;
// Declaration types: k_32_32_32_FLOAT, k_32_32_FLOAT, k_8_8_8_8 and k_16_16 signed.
constexpr std::uint32_t kFloat3 = 0x001A23B9, kFloat2 = 0x002C23A5, kBytes = 0x001A2086, kShort2 = 0x002C2319;
constexpr std::uint32_t kXyzw        = 0x688;
constexpr std::uint32_t kMemoryAlloc = 0xC6000000;

std::uint32_t literalWord(std::uint32_t i, bool pixel)
{
    return (pixel ? 0x41000000U : 0x40000000U) + i * 0x00010003U;
}

std::uint32_t staleWord(std::uint32_t i)
{
    return 0xDEAD0000U + i;
}

std::array<std::uint32_t, 6> fetchWords(const xenos::xe_gpu_texture_fetch_t& fetch)
{
    std::array<std::uint32_t, 6> words{};
    static_assert(sizeof(fetch) == sizeof(words));
    std::memcpy(words.data(), &fetch, sizeof(words));
    return words;
}

// A linear, packed-mip fetch in a form the leader decoder accepts: linear filters, identity swizzle.
std::array<std::uint32_t, 6> leaderFetch(xenos::TextureFormat format, bool cube, std::uint32_t size, unsigned mipMaxLevel, std::uint32_t base, std::uint32_t mips, std::optional<xenos::Endian> endian = {})
{
    xenos::xe_gpu_texture_fetch_t fetch{};
    fetch.type                = xenos::FetchConstantType::kTexture;
    fetch.clamp_x             = cube ? xenos::ClampMode::kClampToEdge : xenos::ClampMode::kRepeat;
    fetch.clamp_y             = cube ? xenos::ClampMode::kClampToEdge : xenos::ClampMode::kRepeat;
    fetch.clamp_z             = cube ? xenos::ClampMode::kClampToEdge : xenos::ClampMode::kRepeat;
    fetch.pitch               = size / 32;
    fetch.format              = format;
    fetch.endianness          = endian ? *endian : (format == xenos::TextureFormat::k_8_8_8_8 ? xenos::Endian::k8in32 : xenos::Endian::k8in16);
    fetch.base_address        = base >> 12;
    fetch.size_2d.width       = size - 1;
    fetch.size_2d.height      = size - 1;
    fetch.size_2d.stack_depth = cube ? 5 : 0;
    fetch.swizzle             = 0x688;
    fetch.mag_filter          = xenos::TextureFilter::kLinear;
    fetch.min_filter          = xenos::TextureFilter::kLinear;
    fetch.mip_filter          = xenos::TextureFilter::kLinear;
    fetch.mip_max_level       = mipMaxLevel;
    fetch.tri_clamp           = 3;
    fetch.dimension           = cube ? xenos::DataDimension::kCube : xenos::DataDimension::k2DOrStacked;
    fetch.packed_mips         = mipMaxLevel ? 1 : 0;
    fetch.mip_address         = mips >> 12;
    return fetchWords(fetch);
}

// A movie plane: linear k_8 at the pitch and extent the reader pins, clamped to the edge, linear
// filters, one level. Luma is 1280x720; each chroma plane is 640x360.
std::array<std::uint32_t, 6> planeFetch(bool chroma, std::uint32_t base)
{
    xenos::xe_gpu_texture_fetch_t fetch{};
    fetch.type           = xenos::FetchConstantType::kTexture;
    fetch.clamp_x        = xenos::ClampMode::kClampToEdge;
    fetch.clamp_y        = xenos::ClampMode::kClampToEdge;
    fetch.clamp_z        = xenos::ClampMode::kClampToEdge;
    fetch.pitch          = chroma ? 24 : 40;
    fetch.format         = xenos::TextureFormat::k_8;
    fetch.endianness     = xenos::Endian::kNone;
    fetch.base_address   = base >> 12;
    fetch.size_2d.width  = chroma ? 639 : 1279;
    fetch.size_2d.height = chroma ? 359 : 719;
    fetch.swizzle        = 0x124;
    fetch.mag_filter     = xenos::TextureFilter::kLinear;
    fetch.min_filter     = xenos::TextureFilter::kLinear;
    fetch.mip_filter     = xenos::TextureFilter::kBaseMap;
    fetch.dimension      = xenos::DataDimension::k2DOrStacked;
    return fetchWords(fetch);
}

const std::array<std::uint32_t, 6> kLumaFetch    = planeFetch(false, 0x01800000);
const std::array<std::uint32_t, 6> kChromaFetch  = planeFetch(true, 0x01A00000);
const std::array<std::uint32_t, 6> kChromaFetch2 = planeFetch(true, 0x01B00000);

struct Element
{
    std::uint32_t offset = 0, type = 0, usage = 0, index = 0, format = 0;
    bool          fetched = true;
};

// One draw form: its vertex layout, shader pair metadata, textures and per-pair state.
struct Form
{
    std::string                               family;
    bool                                      movie = false, band = false;
    std::uint32_t                             stride = 0;
    std::uint32_t                             psWord = 0, program = 0, context = 0, interpolators = 0;
    std::uint32_t                             depth = 0, blend = 0, raster = 0;
    std::size_t                               target = 0;
    std::vector<Element>                      elements;
    std::vector<std::array<std::uint32_t, 6>> textures;
    std::vector<bool>                         cubes;
    std::uint32_t                             psInputs    = 0;
    bool                                      memexportVs = false, memexportPs = false;
    // The movie VS carries a literal table with no records; the leader's carries c252..c255.
    bool vsTable = true;
};

Form bodyForm()
{
    Form form;
    form.family        = "leader";
    form.psWord        = 0x5678;
    form.program       = 0x10010C12;
    form.context       = 4;
    form.interpolators = 0x00070007;
    form.stride        = 52;
    form.depth         = kLeaderDepthControls[0];
    form.blend         = kLeaderBlendControls[0];
    form.raster        = kLeaderRasterControls[0];
    form.elements      = { { 0, kFloat3, 0, 0, 57 }, { 12, kFloat2, 5, 0, 37 }, { 20, kFloat3, 3, 0, 57 }, { 32, kFloat3, 6, 0, 57 }, { 44, kBytes, 1, 0, 6 }, { 48, kBytes, 2, 0, 6 } };
    form.textures      = { leaderFetch(xenos::TextureFormat::k_DXT1, false, 128, 7, kFlat, kFlatMips), leaderFetch(xenos::TextureFormat::k_8_8_8_8, true, 128, 7, kCube, kCubeMips) };
    form.cubes         = { false, true };
    return form;
}

// Another leader's material: seven fetches over an eight-element declaration, the element
// at 32 fetched before the one at 20, a BC2 2D, the cube and a one-level BC1 detail map.
Form secondForm()
{
    Form form;
    form.family        = "leader";
    form.psWord        = 0x9ABC;
    form.program       = 0x10010709;
    form.context       = 4;
    form.interpolators = 0x00070007;
    form.stride        = 72;
    form.depth         = kLeaderDepthControls[0];
    form.blend         = kLeaderBlendControls[2];
    form.raster        = kLeaderRasterControls[1];
    form.elements      = { { 0, kFloat3, 0, 0, 57 }, { 12, kFloat2, 5, 0, 37 }, { 32, kFloat3, 7, 0, 57 }, { 20, kFloat3, 3, 0, 57 }, { 44, kFloat3, 6, 0, 57 }, { 56, kBytes, 1, 0, 6 }, { 60, kBytes, 2, 0, 6 }, { 64, kFloat2, 5, 1, 37, false } };
    form.textures      = { leaderFetch(xenos::TextureFormat::k_DXT2_3, false, 128, 7, kFlat, kFlatMips), leaderFetch(xenos::TextureFormat::k_8_8_8_8, true, 128, 7, kCube, kCubeMips), leaderFetch(xenos::TextureFormat::k_DXT1, false, 64, 0, kDetail, 0) };
    form.cubes         = { false, true, false };
    return form;
}

// One 2D or cube texture of every format the texture decoder accepts, on ten slots as the widest
// leader pair has them: BC1, RGBA8, BC2, BC3, R8, RGB10A2, RGBA16F, RG16F, R32F and the depth format.
Form formatsForm()
{
    auto form   = bodyForm();
    form.psWord = 0x2468;
    form.textures.clear();
    form.cubes.clear();
    using F = xenos::TextureFormat;
    const std::array<std::pair<F, bool>, 10> formats{ { { F::k_DXT1, false }, { F::k_8_8_8_8, true }, { F::k_DXT2_3, false }, { F::k_DXT4_5, false }, { F::k_8, false }, { F::k_2_10_10_10_AS_16_16_16_16, false }, { F::k_16_16_16_16_FLOAT, false }, { F::k_16_16_FLOAT, true }, { F::k_32_FLOAT, false }, { F::k_24_8, false } } };
    for (std::uint32_t slot = 0; slot < formats.size(); ++slot)
    {
        const auto [format, cube] = formats[slot];
        form.textures.push_back(leaderFetch(format, cube, 64, 0, 0x01800000 + slot * 0x00100000, 0, format == F::k_8 ? std::optional(xenos::Endian::kNone) : std::nullopt));
        form.cubes.push_back(cube);
    }
    return form;
}

Form bandForm()
{
    auto form = bodyForm();
    form.band = true;
    return form;
}

Form movieForm()
{
    Form form;
    form.family = "movie";
    form.movie  = true;
    form.stride = kMovieStride;
    form.psWord = 0x1357;
    // The movie's pinned program words, context and interpolators; its pinned state otherwise.
    form.program       = 0x10010101;
    form.context       = 4;
    form.interpolators = 0x10001;
    form.elements      = { { 0, kFloat3, 0, 0, 57 }, { 12, kFloat2, 5, 0, 37 } };
    form.textures      = { kLumaFetch, kChromaFetch, kChromaFetch2 };
    form.cubes         = { false, false, false };
    return form;
}

std::vector<Element> fetched(const Form& form)
{
    std::vector<Element> result;
    for (const auto& element : form.elements)
        if (element.fetched)
            result.push_back(element);
    return result;
}

// Exec clauses of at most six slots over slots 1..count, a fetch for each record and then an
// export slot when the form carries interpolators.
Bytes vsCode(const Form& form)
{
    const auto fetches = std::uint32_t(fetched(form).size());
    const auto count   = fetches + (form.psInputs ? 1 : 0);
    Bytes      code((count + 1) * 12);
    const auto first = std::min(count, 6U), rest = count - first;
    const auto sequence = [&](std::uint32_t from, std::uint32_t to)
    {
        std::uint32_t bits = 0;
        for (std::uint32_t i = from; i < to; ++i)
            if (i < fetches)
                bits |= 1U << ((i - from) * 2);
        return bits;
    };
    put(code, 0, 1 | first << 12 | sequence(0, first) << 16);
    put(code, 4, 0x1000 | (rest ? (1 + first) << 16 | rest << 28 : 0));
    if (rest)
        put(code, 8, 0x10000000 | sequence(first, count));
    if (form.psInputs)
        put(code, (fetches + 1) * 12, 1U << 15);
    if (form.memexportVs)
        put(code, 8, kMemoryAlloc);
    return code;
}

// One texture fetch per form texture, after a clause whose last word makes the digest the form's.
Bytes psCode(const Form& form)
{
    const auto count = std::uint32_t(form.textures.size());
    // Exec clauses of at most six texture fetches over slots 1..count, then one word that makes the digest the form's.
    Bytes      code((count + 2) * 12);
    const auto first = std::min(count, 6U), rest = count - first;
    const auto sequence = [](std::uint32_t n)
    {
        std::uint32_t bits = 0;
        for (std::uint32_t i = 0; i < n; ++i)
            bits |= 1U << (i * 2);
        return bits;
    };
    put(code, 0, 1 | first << 12 | sequence(first) << 16);
    put(code, 4, 0x1000 | (rest ? (1 + first) << 16 | rest << 28 : 0));
    if (rest)
        put(code, 8, 0x10000000 | sequence(rest));
    put(code, (count + 1) * 12, form.psWord);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        put(code, (i + 1) * 12, 1 | i << 20);
        put(code, (i + 1) * 12 + 8, (form.cubes[i] ? 3U : 1U) << 14);
    }
    if (form.memexportPs)
    {
        put(code, 0, 0);
        put(code, 4, 0);
        put(code, 8, kMemoryAlloc);
    }
    return code;
}

std::string digestOf(const Form& form)
{
    return IndexedBufferMicrocodeWordDigest(psCode(form));
}

Bytes literalTable(bool leader)
{
    // c252..c255, the list terminators and one trailing word; the movie's table holds no records.
    Bytes table(leader ? 40 : 32);
    put(table, 16, leader ? 20 : 12);
    if (leader)
    {
        put(table, 20, (252U << 16) | 16U);
        put(table, 24, kLiteralOffset);
    }
    return table;
}

Bytes pixelLiteralTable(std::uint32_t first)
{
    Bytes bytes(20);
    put(bytes, 16, 8);
    put(bytes, 20, (first << 16) | 16);
    put(bytes, 24, kLiteralOffset);
    return bytes;
}

// Texture bytes: a pattern over each span, distinct per slot.
std::pair<Bytes, Bytes> textureBytes(const std::array<std::uint32_t, 6>& fetch, std::uint8_t seed)
{
    NativeTextureMemoryRanges ranges;
    std::string               error;
    UNSCOPED_INFO("synthetic texture ranges: " + error);
    REQUIRE(GetNativeTextureMemoryRanges(fetch, ranges, error));
    Bytes base(ranges.base.size), mips(ranges.mips.size);
    for (std::size_t i = 0; i < base.size(); ++i)
        base[i] = static_cast<std::uint8_t>(i * 7 + seed);
    for (std::size_t i = 0; i < mips.size(); ++i)
        mips[i] = static_cast<std::uint8_t>(i * 5 + seed);
    return { base, mips };
}

std::uint8_t seedOf(std::size_t slot)
{
    return static_cast<std::uint8_t>(3 + slot * 6);
}

// Vertex v's fixture values: distinct per vertex, element and component.
float floatValue(std::uint32_t v, std::uint32_t element, std::uint32_t component)
{
    return float(v * 4 + element * 64 + component) * 0.25F + 1.0F;
}

// The 4 bytes of a k_8_8_8_8 element: distinct per vertex and element, none zero or saturated.
std::uint32_t colorBytes(std::uint32_t v, std::uint32_t element)
{
    std::uint32_t value = 0;
    for (std::uint32_t c = 0; c < 4; ++c)
        value = (value << 8) | (10 + element * 32 + v * 4 + c);
    return value;
}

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

std::uint32_t vertexCount(const Form& form)
{
    return form.movie ? kMovieVertices : kLeaderVertexCount;
}

FakeMemory memoryFor(const Form& form)
{
    FakeMemory memory;
    const auto records = fetched(form);
    auto       vs      = vsCode(form);
    const auto ps      = psCode(form);

    // VS object: header to 912, metadata at +0x100 + 872, the literal table at +0x200 + 872. The fetch
    // templates write r1..rN with an identity swizzle, in the code and in the object, as a corpus
    // draw's fetches may not write r0.
    Bytes vsHeader(912);
    put(vsHeader, 32, kVsResource);
    put(vsHeader, 896, 0x100);
    if (form.vsTable)
        put(vsHeader, 892, 0x200);
    Bytes vsMetadata(36 + records.size() * 4 + (form.psInputs ? form.psInputs * 4 + 4 : 0));
    put(vsMetadata, 4, static_cast<std::uint32_t>(vs.size()));
    put(vsMetadata, 8, form.program);
    put(vsMetadata, 12, form.context);
    put(vsMetadata, 20, form.psInputs << 5);
    put(vsMetadata, 28, static_cast<std::uint32_t>(records.size()));
    for (std::uint32_t i = 0; i < form.psInputs; ++i)
        put(vsMetadata, 36 + records.size() * 4 + i * 4, 0x101 * (i + 1));
    if (form.psInputs)
        put(vsMetadata, 36 + records.size() * 4 + form.psInputs * 4, 0x1000 | std::uint32_t(records.size() + 1));
    for (std::uint32_t i = 0; i < records.size(); ++i)
    {
        put(vsMetadata, 36 + i * 4, (records[i].index << 16) | (records[i].usage << 12) | (i + 1));
        for (const auto& [at, value] : { std::pair<std::size_t, std::uint32_t>{ 0, (1U << 19) | ((i + 1) << 12) }, { 4, kXyzw }, { 8, 0 } })
        {
            put(vs, (i + 1) * 12 + at, value);
            put(vsHeader, 68 + i * 12 + at, value);
        }
    }
    memory.Add(kVsResource, true, vs);
    memory.Add(kVs, false, vsHeader);
    memory.Add(kVs + 0x100 + 872, false, vsMetadata);
    if (form.vsTable)
    {
        memory.Add(kVs + 0x200 + 872, false, literalTable(!form.movie));
        if (!form.movie)
        {
            Bytes values;
            for (std::uint32_t i = 0; i < 16; ++i)
                put(values, i * 4, literalWord(i, false));
            memory.Add(kVsResource + kLiteralOffset, true, values);
        }
    }

    Bytes psHeader(68), psMetadata(32 + form.psInputs * 4);
    put(psHeader, 24, kPsResource);
    put(psHeader, 60, 0x200);
    put(psHeader, 64, 0x100);
    put(psMetadata, 4, static_cast<std::uint32_t>(ps.size()));
    put(psMetadata, 24, form.interpolators);
    put(psMetadata, 20, form.psInputs << 5);
    for (std::uint32_t i = 0; i < form.psInputs; ++i)
        put(psMetadata, 32 + i * 4, 0x11110000 + i * 0x101);
    memory.Add(kPsResource, true, ps);
    memory.Add(kPs, false, psHeader);
    memory.Add(kPs + 0x100 + 40, false, psMetadata);
    memory.Add(kPs + 0x200 + 40, false, pixelLiteralTable(508));
    {
        Bytes values;
        for (std::uint32_t i = 0; i < 16; ++i)
            put(values, i * 4, literalWord(i, true));
        memory.Add(kPsResource + kLiteralOffset, true, values);
    }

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

    // Vertices: every float element carries distinct values; a movie quad has depth zero.
    Bytes vertices(std::size_t(vertexCount(form)) * form.stride);
    for (std::uint32_t v = 0; v < vertexCount(form); ++v)
        for (std::uint32_t e = 0; e < form.elements.size(); ++e)
        {
            const auto& element = form.elements[e];
            const auto  at      = v * form.stride + element.offset;
            if (element.format == 6)
            {
                put(vertices, at, colorBytes(v, e));
                continue;
            }
            for (std::uint32_t c = 0; c < (element.format == 57 ? 3U : 2U); ++c)
                put(vertices, at + c * 4, std::bit_cast<std::uint32_t>(form.movie && e == 0 && c == 2 ? 0.0F : floatValue(v, e, c)));
        }

    Bytes state(0x3500);
    put(state, 0x3194, kPs);
    put(state, 0x3198, kVs);
    put(state, 0x2E2C, kDeclaration);
    if (form.movie)
        memory.Add(kMovieVertexAddress, false, vertices);
    else
    {
        memory.Add(kVertices, true, vertices);
        Bytes indexBuffer(32), indices;
        put(indexBuffer, 0, 0x20000000);
        put(indexBuffer, 24, kIndices);
        memory.Add(kIndexBuffer, false, indexBuffer);
        for (const std::uint16_t index : { 0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7 })
            indices.insert(indices.end(), { std::uint8_t(index >> 8), std::uint8_t(index) });
        memory.Add(kIndices, true, indices);
        put(state, 0x3094, kIndexBuffer);
        state[0x30F0] = static_cast<std::uint8_t>(form.stride / 4);
        put(state, 0x778, kVertices | 3);
        put(state, 0x77C, (std::uint32_t(vertices.size()) / 4) << 2 | 2);
    }

    for (std::size_t slot = 0; slot < form.textures.size(); ++slot)
    {
        const auto base = form.movie ? std::size_t(0x480 + slot * 0x18) : std::size_t(0x480 + slot * 24);
        for (std::size_t i = 0; i < 6; ++i)
            put(state, base + i * 4, form.textures[slot][i]);
        NativeTextureMemoryRanges ranges;
        std::string               error;
        REQUIRE(GetNativeTextureMemoryRanges(form.textures[slot], ranges, error));
        auto [baseBytes, mipBytes] = textureBytes(form.textures[slot], seedOf(slot));
        memory.Add(ranges.base.address, true, baseBytes);
        if (ranges.mips.size)
            memory.Add(ranges.mips.address, true, mipBytes);
    }

    if (form.movie)
    {
        for (const auto [reg, value] : kMovieFixedState)
            put(state, shadowOf(reg), value);
        put(state, shadowOf(0x2200), 0x24F00770);
    }
    else
    {
        for (const auto [reg, value] : kLeaderFixedState)
            put(state, shadowOf(reg), value);
        put(state, shadowOf(0x2082), kLeaderTargetForms[form.target].scissorBottomRight);
        put(state, shadowOf(0x2111), kLeaderTargetForms[form.target].viewportYScale);
        put(state, shadowOf(0x2112), kLeaderTargetForms[form.target].viewportYOffset);
        put(state, shadowOf(0x2200), form.depth);
        put(state, shadowOf(0x2201), form.blend);
        put(state, shadowOf(0x2205), form.raster);
        put(state, shadowOf(0x210E), kAlphaReference);
    }
    // VS constants c0..c255 with stale c252..c255; PS constants c0..c223.
    for (std::uint32_t i = 0; i < 1024; ++i)
        put(state, 0x780 + i * 4, i >= 1008 ? staleWord(i) : 0x3E000000U + i);
    for (std::uint32_t i = 0; i < 896; ++i)
        put(state, 0x1780 + i * 4, 0x3D000000U + i);
    setViewport(state);
    memory.Add(kG, false, state);
    return memory;
}

NativeDrawSubmission submissionFor(const Form& form)
{
    NativeDrawSubmission submission;
    submission.stack = kStack;
    if (form.movie)
    {
        submission.hook      = NativeDrawHook::NonindexedUp;
        submission.caller    = kMovieDrawCaller;
        submission.arguments = { kG, 6, 4, kMovieVertexAddress, kMovieStride, 0, 0, 0 };
        return submission;
    }
    submission.hook      = NativeDrawHook::IndexedBuffer;
    submission.caller    = form.band ? kSceneMeshDrawCaller : kLeaderDrawCaller;
    submission.arguments = { kG, 4, 0, 0, kLeaderIndexCount, 0, 0, 0 };
    return submission;
}

// ---------------------------------------------------------------------------
// The pack.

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
    std::string                contract;
    std::vector<std::uint32_t> pixelSlots;
    bool                       zeroBias = false;
    bool                       pair     = true;
    // A movie VS with no screen-space variant, a leader VS with no world-space one.
    bool wrongSpace = false;
    // The wrapper variants carry no texture bindings.
    bool                       badVertexBindings = false;
    std::optional<std::string> colorTargets;
    std::optional<std::string> alphaFunctions;
    // Pixel variants of a wider table (a scene-wide partner's slot 16) beside the pair's own. The pair's
    // table carries every sample-mode signature (none, every input, the form's pattern) unless
    // `ownSignatureOnly`, which leaves the others to the wider table alone.
    bool extraTable       = false;
    bool ownSignatureOnly = false;
    // Further pixel stages, each paired with the VS, so a registered admission's pins can all be present.
    std::size_t extraPixels = 0;
    // Every listed slot is declared 1d.
    bool oneD = false;
};

// The words of the n-th further pixel stage: the form's own with one byte changed.
Bytes extraPixelWords(const Form& form, std::size_t n)
{
    auto  memory = memoryFor(form);
    Bytes words  = memory.At(kPsResource, true);
    words.back() ^= std::uint8_t(n);
    return words;
}

std::filesystem::path writePack(const Form& form, const PackOptions& options = {})
{
    auto       memory   = memoryFor(form);
    const auto vsWords  = memory.At(kVsResource, true);
    const auto psWords  = memory.At(kPsResource, true);
    const auto metadata = memory.At(kVs + 0x100 + 872, false);
    const auto root     = corpus_fixture::freshRoot("corpus-leader-movie");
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
    std::string sites, registers;
    for (std::size_t i = 0; i < records.size(); ++i)
    {
        sites += std::string(i ? ", " : "") + "{ slot = " + std::to_string(i + 1) + ", destination_register = " + std::to_string(i + 1) + ", mini_fetch = false, predicated = false, predicate_condition = false }";
        registers += std::string(i ? ", " : "") + std::to_string(i + 1);
    }
    std::string definitions = "present = false\nheader = [0, 0, 0, 0]\ntrailing_words = []\nfloats = []\nint4 = []\n";
    if (form.vsTable && !form.movie)
    {
        std::vector<std::uint32_t> values;
        for (std::uint32_t i = 0; i < 16; ++i)
            values.push_back(literalWord(i, false));
        definitions = "present = true\nheader = [0, 0, 0, 0]\ntrailing_words = [0]\nfloats = [{ register = 252, values = " + corpus_fixture::list(values) + " }]\nint4 = []\n";
    }
    else if (form.vsTable)
        definitions = "present = true\nheader = [0, 0, 0, 0]\ntrailing_words = [0]\nfloats = []\nint4 = []\n";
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
        for (std::uint32_t i = 0; i < form.textures.size(); ++i)
            listed.push_back(i);
    for (std::size_t i = 0; i < listed.size(); ++i)
    {
        std::string dimension = listed[i] < form.cubes.size() && form.cubes[listed[i]] ? "cube" : "2d";
        if (options.oneD)
            dimension = "1d";
        textures += std::string(i ? ", " : "") + "{ slot = " + std::to_string(listed[i]) + ", dimension = \"" + dimension + "\" }";
        bindings += std::string(i ? ", " : "") + "{ slot = " + std::to_string(listed[i]) + ", descriptor_index = " + std::to_string(i) + ", dimension = \"" + dimension + "\" }";
    }
    std::vector<std::vector<std::uint32_t>> signatures{ centroid };
    for (const auto& signature : { std::vector<std::uint32_t>{}, inputRegisters })
        if (std::ranges::find(signatures, signature) == signatures.end())
            signatures.push_back(signature);
    const auto variantsOf = [&](const std::string& table, bool own)
    {
        std::string text;
        for (std::size_t i = 0; i < signatures.size(); ++i)
            if (!own || !options.ownSignatureOnly || i == 0)
                text += "[[variants]]\ndxil = \"" + psBody + "\"\ncentroid_inputs = " + corpus_fixture::list(signatures[i]) + "\ntexture_bindings = [" + table + "]\n";
        return text;
    };
    std::string wide;
    if (options.extraTable)
    {
        const auto widerTable = bindings + (bindings.empty() ? "" : ", ") + "{ slot = 16, descriptor_index = " + std::to_string(listed.size()) + ", dimension = \"2d\" }";
        for (std::size_t i = 0; i < signatures.size(); ++i)
            wide += "[[variants]]\ndxil = \"" + psBody + "\"\ncentroid_inputs = " + corpus_fixture::list(signatures[i]) + "\ntexture_bindings = [" + widerTable + "]\n";
    }
    // The movie VS maps pixels to NDC itself (its variant is screen-space); the leader VS is the world-space wrapper.
    const bool        screenSpace = form.movie != options.wrongSpace;
    const std::string space       = screenSpace ? "screen_space_position = true\n" : "";
    corpus_fixture::writeText(root / "stages" / "vs-main" / "stage.toml",
                              identity + "id = \"vs-main\"\nstage = \"vs\"\nword_sha256 = \"" + IndexedBufferMicrocodeWordDigest(vsWords) + "\"\ncode_sha256 = \"" + vsCodeDigest +
                                  "\"\n[[variants]]\ndxil = \"" + vsBody + "\"\n" + space + "texture_bindings = [" + (options.badVertexBindings ? std::string() : bindings) + "]\n" +
                                  (bindings.empty() || options.badVertexBindings ? std::string() : "[[variants]]\ndxil = \"" + vsBody + "\"\n" + space + "texture_bindings = []\n") +
                                  "[requirements]\nuses_loops = false\ntextures = []\nzero_descriptor_bias_slots = []\nvertex_texture_fetch = false\nfetch_destination_registers = [" +
                                  registers + "]\nfetch_sites = [" + sites + "]\nexport_sites = []\n" + reconstruction);
    corpus_fixture::writeText(root / "stages" / "ps-main" / "stage.toml",
                              identity + "id = \"ps-main\"\nstage = \"ps\"\nword_sha256 = \"" + IndexedBufferMicrocodeWordDigest(psWords) + "\"\ncode_sha256 = \"" + psCodeDigest +
                                  "\"\n" + variantsOf(bindings, true) + wide + "[requirements]\nuses_loops = false\ntextures = [" + textures +
                                  "]\nzero_descriptor_bias_slots = " + (options.zeroBias ? corpus_fixture::list(listed) : std::string("[]")) + "\ninputs = " + corpus_fixture::list(inputRegisters) +
                                  "\ncolor_targets = " + options.colorTargets.value_or("[0]") + "\ndepth = false\nalpha_test_applicable = true\nsupported_alpha_functions = " + options.alphaFunctions.value_or("[4, 6]") + "\n");
    std::string stageList = "\"vs-main\", \"ps-main\"", pairList = "{ vertex = \"vs-main\", pixel = \"ps-main\" }";
    for (std::size_t n = 1; n <= options.extraPixels; ++n)
    {
        const auto        extra = extraPixelWords(form, n);
        const std::string id    = "ps-extra-" + std::to_string(n);
        const auto        code  = corpus_fixture::putObject(root, extra, ".ucode.be.bin");
        corpus_fixture::writeText(root / "stages" / id / "stage.toml",
                                  identity + "id = \"" + id + "\"\nstage = \"ps\"\nword_sha256 = \"" + IndexedBufferMicrocodeWordDigest(extra) + "\"\ncode_sha256 = \"" + code +
                                      "\"\n" + variantsOf(bindings, false) + "[requirements]\nuses_loops = false\ntextures = [" + textures +
                                      "]\nzero_descriptor_bias_slots = []\ninputs = " + corpus_fixture::list(inputRegisters) +
                                      "\ncolor_targets = [0]\ndepth = false\nalpha_test_applicable = true\nsupported_alpha_functions = [4, 6]\n");
        stageList += ", \"" + id + "\"";
        pairList += ", { vertex = \"vs-main\", pixel = \"" + id + "\" }";
    }
    corpus_fixture::writeText(root / form.family / "family.toml",
                              "schema_version = 1\nfamily = \"" + form.family + "\"\ncontract = \"" + (options.contract.empty() ? form.family + ".corpus.v1" : options.contract) +
                                  "\"\nstages = [" + stageList + "]\n" + (options.pair ? "pairs = [" + pairList + "]\n" : ""));
    corpus_fixture::writeText(root / "pack.toml", corpus_fixture::packToml("[" + stageList + "]", "[\"" + form.family + "\"]"));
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
    if (form.movie)
        return MakeMovieCorpusDrawFamily(std::move(read), std::move(pack), MovieMicrocodeWordDigest(psCode(form)));
    const auto                            digest = digestOf(form);
    const std::array<std::string_view, 1> band{ std::string_view(digest) };
    return MakeLeaderCorpusDrawFamily(std::move(read), std::move(pack), band);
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

IndexedBufferDrawInputs readLeader(const Form& form, const Parts& parts, FakeMemory& memory, bool corpus = true)
{
    IndexedBufferDrawInputs inputs;
    std::string             error;
    const auto              shaders = LeaderCorpusPixelShaders(*parts.pack, parts.family);
    const bool              read    = ReadIndexedBufferDrawInputs(submissionFor(form), readerFor(memory), shaders, inputs, error, form.band ? IndexedBufferForm::SceneLeader : IndexedBufferForm::Leader, {}, {}, corpus);
    UNSCOPED_INFO("synthetic leader inputs: " + error);
    REQUIRE((read && inputs.inputsComplete));
    return inputs;
}

MovieDrawInputs readMovie(const Form& form, FakeMemory& memory, bool corpus = true)
{
    MovieDrawInputs inputs;
    std::string     error;
    const bool      read = ReadMovieDrawInputs(submissionFor(form), readerFor(memory), inputs, error, MovieMicrocodeWordDigest(psCode(form)), corpus);
    UNSCOPED_INFO("synthetic movie inputs: " + error);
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

using IdentityEdit = std::function<void(CorpusVertexIdentity&)>;

DirectBuild buildLeaderDirect(const Form& form, const Parts& parts, FakeMemory& memory, const IdentityEdit& edit = {}, const std::function<void(IndexedBufferDrawInputs&)>& editInputs = {})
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
    auto inputs = readLeader(form, parts, memory);
    if (editInputs)
        editInputs(inputs);
    result.built = BuildLeaderCorpusDraw(inputs, source, *parts.pack, parts.family, result.recipe, result.detail);
    UNSCOPED_INFO("build detail: " + result.detail);
    return result;
}

DirectBuild buildMovieDirect(const Form& form, const Parts& parts, FakeMemory& memory, const IdentityEdit& edit = {}, const std::function<void(MovieDrawInputs&)>& editInputs = {})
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
    auto inputs = readMovie(form, memory);
    if (editInputs)
        editInputs(inputs);
    MovieTextureCache cache;
    result.built = BuildMovieCorpusDraw(inputs, source, *parts.pack, parts.family, result.recipe, result.detail, cache);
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

Bytes payloadOf(const NativeDrawReplayTexture& texture)
{
    if (texture.textureVersion)
        return *texture.textureVersion->Payload();
    const auto bytes = texture.payloadBytes();
    return { bytes.begin(), bytes.end() };
}

// Every fetched element's decoded values against the guest bytes, one slot per fetch, in record order.
void requireDecoded(const Form& form, const NativeDrawReplayRecipe& recipe)
{
    const auto records = fetched(form);
    UNSCOPED_INFO("the recipe has one slot per fetched attribute");
    REQUIRE((recipe.vertexAttributeCount == records.size() && recipe.vertexStrideBytes == records.size() * 16));
    std::set<std::array<float, 4>> seen;
    for (std::uint32_t v = 0; v < vertexCount(form); ++v)
        for (std::uint32_t r = 0; r < records.size(); ++r)
        {
            const auto& element = records[r];
            const auto  e       = std::uint32_t(std::ranges::find_if(form.elements, [&](const Element& other)
                                                                     {
                                                                  return other.offset == element.offset;
                                                                     }) -
                                                form.elements.begin());
            const auto  slot    = slotOf(recipe, v, r);
            INFO("vertex " << v << " attribute " << r << " usage " << element.usage << " decoded " << slot[0] << " " << slot[1] << " " << slot[2] << " " << slot[3]);
            if (element.format == 6)
            {
                // Normalized unsigned bytes: the 8-in-32 swap makes component c byte 3-c of the guest memory.
                for (std::uint32_t c = 0; c < 4; ++c)
                    REQUIRE(slot[c] == float((colorBytes(v, e) >> (c * 8)) & 0xFF) / 255.0F);
            }
            else
                for (std::uint32_t c = 0; c < (element.format == 57 ? 3U : 2U); ++c)
                    REQUIRE(slot[c] == (form.movie && e == 0 && c == 2 ? 0.0F : floatValue(v, e, c)));
            seen.insert(slot);
        }
    UNSCOPED_INFO("every vertex and usage decodes to its own values");
    REQUIRE(seen.size() == std::size_t(vertexCount(form)) * records.size());
}

std::uint32_t constantWord(const std::vector<std::uint8_t>& constants, std::uint32_t index)
{
    std::uint32_t value = 0;
    REQUIRE(constants.size() >= (index + 1) * 4);
    std::memcpy(&value, constants.data() + index * 4, sizeof(value));
    return value;
}

void requireTextures(const Form& form, const NativeDrawReplayRecipe& recipe)
{
    UNSCOPED_INFO("the texture mask names the sampled slots");
    REQUIRE(recipe.textureMask == (1U << form.textures.size()) - 1);
    std::set<Bytes> payloads;
    for (std::size_t slot = 0; slot < form.textures.size(); ++slot)
    {
        NativeTextureMemoryRanges ranges;
        std::string               error;
        REQUIRE(GetNativeTextureMemoryRanges(form.textures[slot], ranges, error));
        auto [base, mips] = textureBytes(form.textures[slot], seedOf(slot));
        NativeDrawReplayTexture expected;
        UNSCOPED_INFO("the expected texture decodes: " + error);
        REQUIRE(DecodeNativeTextureVersioned(form.textures[slot], base, mips, expected, error));
        const auto& bound = recipe.textures[slot];
        INFO("texture slot " << slot);
        UNSCOPED_INFO("the bound texture is the decode of this draw's own bytes");
        REQUIRE((bound.width == expected.width && bound.height == expected.height && bound.format == expected.format && bound.dimension == expected.dimension && bound.mipLevels == expected.mipLevels &&
                 payloadOf(bound) == payloadOf(expected)));
        UNSCOPED_INFO("the slot's dimension is the form's");
        REQUIRE(bound.dimension == (form.cubes[slot] ? NativeDrawReplayTextureDimension::TextureCube : NativeDrawReplayTextureDimension::Texture2D));
        payloads.insert(payloadOf(bound));
    }
    UNSCOPED_INFO("each slot holds its own bytes");
    REQUIRE(payloads.size() == form.textures.size());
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
    requireTextures(form, recipe);
    UNSCOPED_INFO("the draw writes one target");
    REQUIRE(recipe.extraTargetCount == 0);
    if (form.movie)
    {
        UNSCOPED_INFO("the movie draws opaque");
        REQUIRE((recipe.blend.sourceColor == NativeDrawReplayBlendFactor::One && recipe.blend.destinationColor == NativeDrawReplayBlendFactor::Zero));
        UNSCOPED_INFO("the 4-vertex strip is drawn as two triangles");
        REQUIRE(recipe.indexCount == 6);
        // c252..c255 come from the pixel record; the VS constants keep the shadow's words.
        for (std::uint32_t i = 0; i < 16; ++i)
        {
            INFO("pixel constant dword " << i);
            REQUIRE(constantWord(recipe.pixelConstants, 1008 + i) == literalWord(i, true));
        }
        UNSCOPED_INFO("a VS constant keeps the shadow's value");
        REQUIRE(constantWord(recipe.vertexConstants, 1007) == 0x3E000000U + 1007);
        return;
    }
    const std::array<std::uint32_t, 12> expected{ 0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7 };
    UNSCOPED_INFO("the recipe holds the draw's own indices");
    REQUIRE((recipe.indexSpan().size() == expected.size() && std::ranges::equal(recipe.indexSpan(), expected)));
    // The VS records c252..c255 and the PS its own; the shadow's stale words are replaced.
    for (std::uint32_t i = 0; i < 16; ++i)
    {
        INFO("vertex constant dword " << i);
        REQUIRE(constantWord(recipe.vertexConstants, 1008 + i) == literalWord(i, false));
    }
    UNSCOPED_INFO("a constant outside the record keeps the shadow's value");
    REQUIRE(constantWord(recipe.vertexConstants, 1007) == 0x3E000000U + 1007);
    // The pixel stage's record overlays the same registers of the pixel constants.
    for (std::uint32_t i = 0; i < 16; ++i)
    {
        INFO("pixel constant dword " << i);
        REQUIRE(constantWord(recipe.pixelConstants, 1008 + i) == literalWord(i, true));
    }
    UNSCOPED_INFO("a pixel constant outside the record keeps the shadow's value");
    REQUIRE(constantWord(recipe.pixelConstants, 100) == 0x3D000000U + 100);
    // The form's blend, depth and culling state.
    if (form.psWord == 0x5678 || form.psWord == 0x2468)
    {
        UNSCOPED_INFO("source-alpha blend on color, back-face culling, depth written");
        REQUIRE((recipe.blend.sourceColor == NativeDrawReplayBlendFactor::SourceAlpha && recipe.blend.destinationColor == NativeDrawReplayBlendFactor::InverseSourceAlpha &&
                 recipe.blend.sourceAlpha == NativeDrawReplayBlendFactor::One && recipe.blend.destinationAlpha == NativeDrawReplayBlendFactor::Zero && recipe.rasterizer.cull == 2 &&
                 recipe.depth.enabled && recipe.depth.writeEnabled));
    }
    else
    {
        UNSCOPED_INFO("source-alpha color and alpha blend, no culling");
        REQUIRE((recipe.blend.sourceColor == NativeDrawReplayBlendFactor::SourceAlpha && recipe.blend.destinationColor == NativeDrawReplayBlendFactor::InverseSourceAlpha &&
                 recipe.blend.sourceAlpha == NativeDrawReplayBlendFactor::SourceAlpha && recipe.blend.destinationAlpha == NativeDrawReplayBlendFactor::InverseSourceAlpha && recipe.rasterizer.cull == 0));
    }
}

// The draw's own captured identity must be the fresh one, field by field.
void staleIdentity(const Form& form)
{
    const auto        parts  = partsFor(form);
    auto              memory = memoryFor(form);
    const std::string stale  = form.family + "_corpus_identity_stale";
    const auto        build  = [&](FakeMemory& held, const IdentityEdit& edit)
    {
        return form.movie ? buildMovieDirect(form, parts, held, edit) : buildLeaderDirect(form, parts, held, edit);
    };
    {
        const auto fresh = build(memory, {});
        UNSCOPED_INFO("the fresh identity builds");
        REQUIRE((fresh.built && fresh.identityReads == 1));
    }
    std::vector<std::pair<const char*, IdentityEdit>> edits{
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
        { "trailing words", [](CorpusVertexIdentity& identity)
          {
              identity.definitions.trailingWords.push_back(1);
          } },
    };
    if (!form.movie)
    {
        edits.push_back({ "literal values", [](CorpusVertexIdentity& identity)
                          {
                              identity.definitions.floats[0].values[5] ^= 1;
                          } });
        edits.push_back({ "literal register", [](CorpusVertexIdentity& identity)
                          {
                              identity.definitions.floats[0].registerIndex = 251;
                          } });
    }
    else
        edits.push_back({ "literal records", [](CorpusVertexIdentity& identity)
                          {
                              identity.definitions.floats.push_back({ 0, { 1, 2, 3, 4 } });
                          } });
    for (const auto& [name, edit] : edits)
    {
        const auto out = build(memory, edit);
        UNSCOPED_INFO(std::string("an identity with other ") + name + " is refused");
        REQUIRE((!out.built && out.detail == stale));
    }
    // The draw's own captured shader objects answer for it: the live binding may change once the
    // inputs are read, and must not change the draw.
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
    if (form.band)
    {
        // The backdrop's call site also carries the scene family's draws: a pair this family does not list is theirs.
        UNSCOPED_INFO("a band draw of an unlisted pair is left to the scene family: " + out.detail);
        REQUIRE((out.result == NativeDrawFamilyResult::NotMine && out.detail.empty()));
        // Another vertex shader that shares the pixel stage, which the pack lacks.
        auto       scene  = memoryFor(form);
        const auto listed = partsFor(form);
        scene.At(kVsResource, true)[3] ^= 2;
        const auto other = callFamily(form, listed.pack, scene);
        UNSCOPED_INFO("a band draw whose vertex shader the pack lacks is refused under the resolver's name: " + other.detail);
        REQUIRE((other.result == NativeDrawFamilyResult::Refused && !other.detail.empty()));
        // A scene triangle strip with a band pixel stage is the scene family's, whatever pair it names.
        auto       strip             = memoryFor(form);
        const auto stripParts        = partsFor(form);
        auto       stripSubmission   = submissionFor(form);
        stripSubmission.arguments[1] = 6;
        NativeDrawReplayRecipe stripRecipe;
        std::string            stripDetail;
        const auto             stripFamily = familyFor(form, stripParts.pack, readerFor(strip));
        const auto             stripResult = stripFamily(stripSubmission, stripRecipe, stripDetail);
        UNSCOPED_INFO("a band strip is left to the scene family: " + stripDetail);
        REQUIRE((stripResult == NativeDrawFamilyResult::NotMine && stripDetail.empty()));
        // The leader's own call site refuses both.
        auto world        = form;
        world.band        = false;
        auto leaderMemory = memoryFor(world);
        leaderMemory.At(kVsResource, true)[3] ^= 2;
        const auto refused = callFamily(world, partsFor(world).pack, leaderMemory);
        UNSCOPED_INFO("the leader's own call site refuses it: " + refused.detail);
        REQUIRE((refused.result == NativeDrawFamilyResult::Refused && !refused.detail.empty()));
        auto leaderStrip       = memoryFor(world);
        auto leaderSub         = submissionFor(world);
        leaderSub.arguments[1] = 6;
        NativeDrawReplayRecipe leaderRecipe;
        std::string            leaderDetail;
        const auto             leaderResult = familyFor(world, partsFor(world).pack, readerFor(leaderStrip))(leaderSub, leaderRecipe, leaderDetail);
        UNSCOPED_INFO("the leader's own call site refuses a strip: " + leaderDetail);
        REQUIRE((leaderResult == NativeDrawFamilyResult::Refused && leaderDetail == "leader_unsupported_draw_tuple"));
        return;
    }
    UNSCOPED_INFO("a pair the family does not list is refused");
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == form.family + "_corpus_pair_unlisted"));
}

// Several errors at once are named in the catalog's order, and an earlier refusal comes before the
// identity is read.
void leaderErrorOrder(const Form& form)
{
    const auto parts = partsFor(form);
    const auto early = [&](FakeMemory& memory, const std::function<void(IndexedBufferDrawInputs&)>& edit)
    {
        return buildLeaderDirect(form, parts, memory, {}, edit);
    };
    {
        auto       memory = memoryFor(form);
        const auto tuple  = early(memory, [](IndexedBufferDrawInputs& inputs)
                                  {
                                     inputs.primitive = 6;
                                  });
        UNSCOPED_INFO("the tuple is refused at the catalog's place: " + tuple.detail);
        REQUIRE((!tuple.built && tuple.identityReads == 0U && tuple.detail == "leader_unsupported_draw_tuple"));
        const auto both = early(memory, [](IndexedBufferDrawInputs& inputs)
                                {
                                    inputs.primitive = 6;
                                    inputs.state[0x2ABC] |= 0x40;
                                    put(inputs.vertexMetadata, 28, 0);
                                });
        UNSCOPED_INFO("the tuple comes before the zpass check: " + both.detail);
        REQUIRE((!both.built && both.identityReads == 0 && both.detail == "leader_unsupported_draw_tuple"));
        const auto zpass = early(memory, [](IndexedBufferDrawInputs& inputs)
                                 {
                                     inputs.state[0x2ABC] |= 0x40;
                                     put(inputs.vertexMetadata, 28, 0);
                                 });
        UNSCOPED_INFO("the zpass check comes before the fetch count: " + zpass.detail);
        REQUIRE((!zpass.built && zpass.identityReads == 0 && startsWith(zpass.detail, "leader_conditional_or_recorded_shader")));
        const auto count = early(memory, [](IndexedBufferDrawInputs& inputs)
                                 {
                                     put(inputs.vertexMetadata, 28, 0);
                                     inputs.streams = { 1 };
                                 });
        UNSCOPED_INFO("the fetch count comes before the stream form: " + count.detail);
        REQUIRE((!count.built && count.identityReads == 0 && count.detail == "leader_fetch_count"));
        const auto other = early(memory, [](IndexedBufferDrawInputs& inputs)
                                 {
                                     put(inputs.vertexMetadata, 28, 3);
                                     inputs.streams = { 1 };
                                 });
        UNSCOPED_INFO("a count no listed pair fetches comes before the stream form: " + other.detail);
        REQUIRE((!other.built && other.identityReads == 0 && other.detail == "leader_fetch_count"));
        const auto stream = early(memory, [](IndexedBufferDrawInputs& inputs)
                                  {
                                      inputs.streams = { 1 };
                                      inputs.vertexLiteralRegisters.clear();
                                  });
        UNSCOPED_INFO("the stream form is named: " + stream.detail);
        REQUIRE((!stream.built && stream.identityReads == 0 && stream.detail == "leader_stream_form"));
    }
    {
        // A bad declaration offset and a bad fixed-state register: the offset, with no identity read.
        auto memory = memoryFor(form);
        put(memory.At(kDeclaration, false), 52 + 12, form.elements[1].offset + 2);
        put(memory.At(kG, false), shadowOf(0x2101), 5);
        const auto out = buildLeaderDirect(form, parts, memory);
        UNSCOPED_INFO("the offset comes before the identity and the fixed state: " + out.detail);
        REQUIRE((!out.built && out.identityReads == 0 && out.detail == "adapter_attribute_offset"));
    }
    {
        // A stale identity and a bad fixed-state register: the stale identity.
        auto memory = memoryFor(form);
        put(memory.At(kG, false), shadowOf(0x2101), 5);
        const auto out = buildLeaderDirect(form, parts, memory, [](CorpusVertexIdentity& identity)
                                           {
                                               identity.vertexCode[20] ^= 1;
                                           });
        UNSCOPED_INFO("the identity comes before the fixed state: " + out.detail);
        REQUIRE((!out.built && out.detail == "leader_corpus_identity_stale"));
        auto other = memoryFor(form);
        put(other.At(kG, false), shadowOf(0x2101), 5);
        const auto fixed = buildLeaderDirect(form, parts, other);
        UNSCOPED_INFO("the fixed state is named: " + fixed.detail);
        REQUIRE((!fixed.built && startsWith(fixed.detail, "leader_fixed_state 0x2101")));
    }
    {
        // Another declaration format and a bad fixed-state register, target form and viewport shadow: the layout.
        auto changed               = form;
        changed.elements[1].type   = kShort2;
        changed.elements[1].format = 25;
        const auto changedParts    = partsFor(changed);
        auto       memory          = memoryFor(changed);
        const auto layout          = callFamily(changed, changedParts.pack, memory);
        UNSCOPED_INFO("another layout is refused under the family's name: " + layout.detail);
        REQUIRE((layout.result == NativeDrawFamilyResult::Refused && layout.detail == "leader_vertex_fetch_layout"));
        auto other = memoryFor(changed);
        put(other.At(kG, false), shadowOf(0x2101), 5);
        put(other.At(kG, false), 0x3168, 0x12345678);
        const auto several = callFamily(changed, changedParts.pack, other);
        UNSCOPED_INFO("the layout comes before the fixed state and the viewport: " + several.detail);
        REQUIRE((several.result == NativeDrawFamilyResult::Refused && several.detail == "leader_vertex_fetch_layout"));
    }
    {
        // The fixed state, the target form, the depth, blend and raster controls, each before the next.
        auto memory = memoryFor(form);
        put(memory.At(kG, false), shadowOf(0x2082), 0x12345);
        put(memory.At(kG, false), shadowOf(0x2200), 1);
        put(memory.At(kG, false), shadowOf(0x2201), 1);
        put(memory.At(kG, false), shadowOf(0x2205), 1);
        const auto target = buildLeaderDirect(form, parts, memory);
        UNSCOPED_INFO("the target form comes before the depth control: " + target.detail);
        REQUIRE((!target.built && startsWith(target.detail, "leader_target_form")));
        auto depth = memoryFor(form);
        put(depth.At(kG, false), shadowOf(0x2200), 1);
        put(depth.At(kG, false), shadowOf(0x2201), 1);
        put(depth.At(kG, false), shadowOf(0x2205), 1);
        const auto depthOut = buildLeaderDirect(form, parts, depth);
        UNSCOPED_INFO("the depth control comes before the blend: " + depthOut.detail);
        REQUIRE((!depthOut.built && depthOut.detail == "leader_depth_control: 0x1"));
        auto blend = memoryFor(form);
        put(blend.At(kG, false), shadowOf(0x2201), 1);
        put(blend.At(kG, false), shadowOf(0x2205), 1);
        const auto blendOut = buildLeaderDirect(form, parts, blend);
        UNSCOPED_INFO("the blend control comes before the raster: " + blendOut.detail);
        REQUIRE((!blendOut.built && blendOut.detail == "leader_blend_control: 0x1"));
        auto raster = memoryFor(form);
        put(raster.At(kG, false), shadowOf(0x2205), 1);
        const auto rasterOut = buildLeaderDirect(form, parts, raster);
        UNSCOPED_INFO("the raster control is named: " + rasterOut.detail);
        REQUIRE((!rasterOut.built && rasterOut.detail == "leader_raster_control: 0x1"));
    }
    {
        // A texture descriptor that disagrees with its shadow, and a viewport shadow that disagrees: the texture.
        auto memory = memoryFor(form);
        put(memory.At(kG, false), 0x480 + 8, word(memory.At(kG, false), 0x480 + 8) ^ 1);
        put(memory.At(kG, false), 0x3168, 0x12345678);
        const auto out = buildLeaderDirect(form, parts, memory, {}, [&](IndexedBufferDrawInputs& inputs)
                                           {
                                               inputs.textureFetches[0][2] ^= 4;
                                           });
        UNSCOPED_INFO("the texture shadow comes before the viewport shadow: " + out.detail);
        REQUIRE((!out.built && out.detail == "leader_texture_fetch_mismatch"));
        auto viewport = memoryFor(form);
        put(viewport.At(kG, false), 0x3168, 0x12345678);
        const auto viewportOut = buildLeaderDirect(form, parts, viewport);
        UNSCOPED_INFO("the viewport shadow is named: " + viewportOut.detail);
        REQUIRE((!viewportOut.built && viewportOut.detail == "leader_viewport_shadow_scale_mismatch"));
    }
    {
        // A short swizzle table, a bad declaration offset: the patch's input extent.
        auto memory = memoryFor(form);
        put(memory.At(kDeclaration, false), 52 + 12, form.elements[1].offset + 2);
        const auto out = buildLeaderDirect(form, parts, memory, {}, [](IndexedBufferDrawInputs& inputs)
                                           {
                                               inputs.swizzleTable.resize(8);
                                           });
        UNSCOPED_INFO("the input extent comes before the offset: " + out.detail);
        REQUIRE((!out.built && out.identityReads == 0 && out.detail == "adapter_patch_input_extent"));
    }
}

void movieErrorOrder(const Form& form)
{
    const auto parts = partsFor(form);
    const auto early = [&](FakeMemory& memory, const std::function<void(MovieDrawInputs&)>& edit)
    {
        return buildMovieDirect(form, parts, memory, {}, edit);
    };
    {
        auto       memory = memoryFor(form);
        const auto tuple  = early(memory, [](MovieDrawInputs& inputs)
                                  {
                                     inputs.arguments.primitive = 4;
                                  });
        UNSCOPED_INFO("the tuple is refused at the catalog's place: " + tuple.detail);
        REQUIRE((!tuple.built && tuple.identityReads == 0U && tuple.detail == "movie_unsupported_nonindexed_up_tuple"));
        const auto both = early(memory, [](MovieDrawInputs& inputs)
                                {
                                    inputs.arguments.primitive = 4;
                                    inputs.state[0x2ABC] |= 0x40;
                                    inputs.declaration.resize(12);
                                });
        UNSCOPED_INFO("the tuple comes before the zpass check: " + both.detail);
        REQUIRE((!both.built && both.identityReads == 0 && both.detail == "movie_unsupported_nonindexed_up_tuple"));
        const auto zpass = early(memory, [](MovieDrawInputs& inputs)
                                 {
                                     inputs.state[0x2ABC] |= 0x40;
                                     inputs.declaration.resize(12);
                                 });
        UNSCOPED_INFO("the zpass check comes before the fetch count: " + zpass.detail);
        REQUIRE((!zpass.built && zpass.identityReads == 0 && zpass.detail == "movie_conditional_or_recorded_shader"));
        const auto count = early(memory, [](MovieDrawInputs& inputs)
                                 {
                                     inputs.declaration.resize(12);
                                     inputs.literals.clear();
                                 });
        UNSCOPED_INFO("the fetch count comes before the literal shape: " + count.detail);
        REQUIRE((!count.built && count.identityReads == 0 && count.detail == "movie_fetch_count"));
        const auto literals = early(memory, [](MovieDrawInputs& inputs)
                                    {
                                        inputs.literals.clear();
                                    });
        UNSCOPED_INFO("the literal shape is named: " + literals.detail);
        REQUIRE((!literals.built && literals.identityReads == 0 && literals.detail == "movie_literal_shape"));
    }
    {
        auto memory = memoryFor(form);
        put(memory.At(kDeclaration, false), 52 + 12, form.elements[1].offset + 2);
        put(memory.At(kG, false), shadowOf(0x2101), 5);
        const auto out = buildMovieDirect(form, parts, memory);
        UNSCOPED_INFO("the offset comes before the identity and the fixed state: " + out.detail);
        REQUIRE((!out.built && out.identityReads == 0 && out.detail == "adapter_attribute_offset"));
    }
    {
        auto memory = memoryFor(form);
        put(memory.At(kG, false), shadowOf(0x2101), 5);
        const auto out = buildMovieDirect(form, parts, memory, [](CorpusVertexIdentity& identity)
                                          {
                                              identity.vertexCode[20] ^= 1;
                                          });
        UNSCOPED_INFO("the identity comes before the fixed state: " + out.detail);
        REQUIRE((!out.built && out.detail == "movie_corpus_identity_stale"));
        auto other = memoryFor(form);
        put(other.At(kG, false), shadowOf(0x2101), 5);
        const auto fixed = buildMovieDirect(form, parts, other);
        UNSCOPED_INFO("the fixed state is named: " + fixed.detail);
        REQUIRE((!fixed.built && startsWith(fixed.detail, "movie_state 0x2101")));
    }
    {
        // Another declaration format, a bad fixed-state register and a viewport shadow that disagrees: the layout.
        auto changed               = form;
        changed.elements[1].type   = kShort2;
        changed.elements[1].format = 25;
        const auto changedParts    = partsFor(changed);
        auto       memory          = memoryFor(changed);
        const auto layout          = callFamily(changed, changedParts.pack, memory);
        UNSCOPED_INFO("another layout is refused under the family's name: " + layout.detail);
        REQUIRE((layout.result == NativeDrawFamilyResult::Refused && layout.detail == "movie_patched_vs_identity"));
        auto other = memoryFor(changed);
        put(other.At(kG, false), shadowOf(0x2101), 5);
        put(other.At(kG, false), 0x3168, 0x12345678);
        const auto several = callFamily(changed, changedParts.pack, other);
        UNSCOPED_INFO("the layout comes before the fixed state and the viewport: " + several.detail);
        REQUIRE((several.result == NativeDrawFamilyResult::Refused && several.detail == "movie_patched_vs_identity"));
    }
    {
        // A bad stencil-control word, a texture shadow that disagrees and a viewport shadow that disagrees.
        auto memory = memoryFor(form);
        put(memory.At(kG, false), shadowOf(0x2200), 1);
        put(memory.At(kG, false), 0x3168, 0x12345678);
        const auto out = buildMovieDirect(form, parts, memory);
        UNSCOPED_INFO("the 0x2200 form comes before the viewport shadow: " + out.detail);
        REQUIRE((!out.built && out.detail == "movie_state 0x2200: 0x1"));
        auto texture = memoryFor(form);
        put(texture.At(kG, false), 0x3168, 0x12345678);
        const auto textureOut = buildMovieDirect(form, parts, texture, {}, [](MovieDrawInputs& inputs)
                                                 {
                                                     inputs.planes[1].fetch[2] ^= 1;
                                                 });
        UNSCOPED_INFO("the texture shadow comes before the viewport shadow: " + textureOut.detail);
        REQUIRE((!textureOut.built && textureOut.detail == "movie_texture_fetch_mismatch"));
        auto viewport = memoryFor(form);
        put(viewport.At(kG, false), 0x3168, 0x12345678);
        const auto viewportOut = buildMovieDirect(form, parts, viewport);
        UNSCOPED_INFO("the viewport shadow is named: " + viewportOut.detail);
        REQUIRE((!viewportOut.built && viewportOut.detail == "movie_viewport_shadow_scale_mismatch"));
    }
    {
        auto memory = memoryFor(form);
        put(memory.At(kDeclaration, false), 52 + 12, form.elements[1].offset + 2);
        const auto out = buildMovieDirect(form, parts, memory, {}, [](MovieDrawInputs& inputs)
                                          {
                                              inputs.swizzleTable.resize(8);
                                          });
        UNSCOPED_INFO("the input extent comes before the offset: " + out.detail);
        REQUIRE((!out.built && out.identityReads == 0 && out.detail == "adapter_patch_input_extent"));
    }
}

// The pixel stage's exported targets and the pack's alpha functions.
void outputs()
{
    std::string summary, error;
    for (const auto& form : { bodyForm(), movieForm() })
    {
        const auto admit = [&](const Parts& parts)
        {
            return form.movie ? AdmitMovieCorpusFamily(*parts.pack, MovieMicrocodeWordDigest(psCode(form)), summary, error) : AdmitLeaderCorpusFamily(*parts.pack, {}, summary, error);
        };
        // The draw binds RT0 alone; the stage's further exports are discarded.
        for (const char* exports : { "[0, 1]", "[0, 1, 2, 3]" })
        {
            const auto extra = partsFor(form, { .colorTargets = exports });
            UNSCOPED_INFO(form.family + " PS that also exports " + exports + " is admitted: " + error);
            REQUIRE(admit(extra));
            auto       memory = memoryFor(form);
            const auto out    = callFamily(form, extra.pack, memory);
            UNSCOPED_INFO(form.family + " PS that also exports " + exports + " is drawn: " + out.detail);
            REQUIRE((out.result == NativeDrawFamilyResult::Built && out.detail.empty()));
        }
        // A bound RT0 the stage never writes stays refused.
        const auto other = partsFor(form, { .colorTargets = "[1]" });
        UNSCOPED_INFO(form.family + " PS that exports RT1 alone is not admitted");
        REQUIRE((!admit(other) && error == form.family + "_family_color_targets: ps-main"));
        auto       memory = memoryFor(form);
        const auto out    = callFamily(form, other.pack, memory);
        UNSCOPED_INFO(form.family + " PS that exports RT1 alone is refused at the draw: " + out.detail);
        REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == form.family + "_color_targets"));
    }
    const auto leader   = bodyForm();
    const auto lessOnly = partsFor(leader, { .alphaFunctions = "[6]" });
    UNSCOPED_INFO("a leader PS without the Greater alpha test is not admitted");
    REQUIRE((!AdmitLeaderCorpusFamily(*lessOnly.pack, {}, summary, error) && error == "leader_family_alpha_function: ps-main"));
    auto       lessMemory = memoryFor(leader);
    const auto lessOut    = callFamily(leader, lessOnly.pack, lessMemory);
    UNSCOPED_INFO("and the draw is refused by the common guard: " + lessOut.detail);
    REQUIRE((lessOut.result == NativeDrawFamilyResult::Refused && lessOut.detail == "leader_recipe_rejected: alpha_function_unsupported"));
}

// The bound textures' descriptor words reach the zero-bias guard: each slot's own words, and a nonzero slot.
void biasGuard()
{
    // The movie's equal filters allow a bias in the sampler, so the common guard is the refusal.
    const auto form     = movieForm();
    const auto parts    = partsFor(form, { .zeroBias = true });
    auto       unbiased = memoryFor(form);
    {
        const auto out = callFamily(form, parts.pack, unbiased);
        UNSCOPED_INFO("a zero-bias stage builds with unbiased descriptors: " + out.detail);
        REQUIRE(out.result == NativeDrawFamilyResult::Built);
    }
    for (std::size_t slot = 0; slot < form.textures.size(); ++slot)
    {
        auto  biased = memoryFor(form);
        auto& state  = biased.At(kG, false);
        put(state, 0x480 + slot * 0x18 + 4 * 4, form.textures[slot][4] | (3U << 12));
        const auto out = callFamily(form, parts.pack, biased);
        UNSCOPED_INFO("a zero-bias stage refuses the biased descriptor of slot " + std::to_string(slot) + ": " + out.detail);
        REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == "movie_recipe_rejected: descriptor_lod_bias_nonzero"));
    }
    // The leader sampler refuses a nonzero bias itself, before the guard; the guard still gets the descriptors.
    const auto leader       = bodyForm();
    const auto leaderParts  = partsFor(leader, { .zeroBias = true });
    auto       leaderMemory = memoryFor(leader);
    const auto leaderBuilt  = callFamily(leader, leaderParts.pack, leaderMemory);
    UNSCOPED_INFO("a leader zero-bias stage builds with unbiased descriptors: " + leaderBuilt.detail);
    REQUIRE(leaderBuilt.result == NativeDrawFamilyResult::Built);
    for (std::size_t slot = 0; slot < leader.textures.size(); ++slot)
    {
        auto biased = memoryFor(leader);
        put(biased.At(kG, false), 0x480 + slot * 24 + 4 * 4, leader.textures[slot][4] | (3U << 12));
        const auto out = callFamily(leader, leaderParts.pack, biased);
        UNSCOPED_INFO("a leader zero-bias stage refuses the biased descriptor of slot " + std::to_string(slot) + ": " + out.detail);
        REQUIRE((out.result == NativeDrawFamilyResult::Refused && !out.detail.empty()));
    }
}

// A pixel stage with a 1d slot is named for it, not for the sampler decode of the
// guest texture bound there.
void oneDimensionalSlot()
{
    const auto leader = bodyForm();
    const auto parts  = partsFor(leader, { .oneD = true });
    auto       memory = memoryFor(leader);
    const auto out    = callFamily(leader, parts.pack, memory);
    UNSCOPED_INFO("a leader pixel stage with 1d slots is refused as corpus_texture_1d: " + out.detail);
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == "corpus_texture_1d"));

    // A live 1D guest descriptor fails the shared reader's texture-range decode
    // first, whatever dimension the stage declares.
    xenos::xe_gpu_texture_fetch_t guest{};
    std::memcpy(&guest, leader.textures[0].data(), sizeof(guest));
    guest.dimension = xenos::DataDimension::k1D;
    std::array<std::uint32_t, 6> words{};
    std::memcpy(words.data(), &guest, sizeof(words));
    for (const auto& served : { parts, partsFor(leader) })
    {
        auto live = memoryFor(leader);
        for (std::size_t i = 0; i < words.size(); ++i)
            put(live.At(kG, false), 0x480 + i * 4, words[i]);
        const auto refused = callFamily(leader, served.pack, live);
        UNSCOPED_INFO("a live 1D guest descriptor is refused by the texture-range decode: " + refused.detail);
        REQUIRE((refused.result == NativeDrawFamilyResult::Refused && refused.detail == "indexed_buffer_texture_range: unsupported native texture fetch representation"));
    }
}

// The memory-export guard applies to both stages of every form.
void memoryExport()
{
    for (auto form : { bodyForm(), movieForm() })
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
    // The leader's VS records are captured whole: another value, or another record, is not served.
    const auto form  = bodyForm();
    const auto parts = partsFor(form);
    {
        auto memory = memoryFor(form);
        put(memory.At(kVsResource + kLiteralOffset, true), 4 * 7, 0x12345678);
        const auto out = callFamily(form, parts.pack, memory);
        UNSCOPED_INFO("another VS literal value is not served: " + out.detail);
        REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == "no_corpus_candidate"));
    }
    {
        auto memory = memoryFor(form);
        put(memory.At(kVs + 0x200 + 872, false), 20, (251U << 16) | 16U);
        const auto out = callFamily(form, parts.pack, memory);
        UNSCOPED_INFO("another VS literal register is not served: " + out.detail);
        REQUIRE((out.result == NativeDrawFamilyResult::Refused && !out.detail.empty()));
    }
    // The movie's pixel record must be the one the form loads.
    const auto movie      = movieForm();
    const auto movieParts = partsFor(movie);
    auto       memory     = memoryFor(movie);
    put(memory.At(kPs + 0x200 + 40, false), 20, (507U << 16) | 16U);
    const auto out = callFamily(movie, movieParts.pack, memory);
    UNSCOPED_INFO("another pixel literal shape is refused: " + out.detail);
    REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail == "movie_literal_shape"));
}

void admission()
{
    std::string summary, error;
    for (const auto& form : { bodyForm(), movieForm() })
    {
        const auto  parts  = partsFor(form);
        const auto  digest = form.movie ? MovieMicrocodeWordDigest(psCode(form)) : digestOf(form);
        const auto  prefix = digest.substr(0, 16);
        const auto& name   = form.family;
        const auto  admit  = [&](const NativeCorpusPack& pack, std::string_view asked)
        {
            const std::array<std::string_view, 1> required{ asked };
            return form.movie ? AdmitMovieCorpusFamily(pack, asked, summary, error) : AdmitLeaderCorpusFamily(pack, required, summary, error);
        };
        UNSCOPED_INFO(name + " admits its own form: " + error);
        REQUIRE((admit(*parts.pack, digest) && summary == (form.movie ? "(1 forms, 1 pairs)" : "(1 pixel stages, 1 pairs)")));
        const auto wrong = partsFor(form, { .contract = name + ".corpus.v0" });
        UNSCOPED_INFO(name + " refuses another contract: " + error);
        REQUIRE((!admit(*wrong.pack, digest) && error == name + "_family_contract: " + name + ".corpus.v0"));
        const auto foreign = partsFor(form.movie ? bodyForm() : movieForm());
        UNSCOPED_INFO(name + " refuses a pack without its manifest: " + error);
        REQUIRE((!admit(*foreign.pack, digest) && error == name + "_family_missing"));
        const auto unpaired = partsFor(form, { .pair = false });
        UNSCOPED_INFO(name + " refuses a family without the pair: " + error);
        REQUIRE((!admit(*unpaired.pack, digest) && error == name + "_family_pairs: " + prefix));
        const auto space = partsFor(form, { .wrongSpace = true });
        UNSCOPED_INFO(name + " refuses a pair whose VS has the other space's variant: " + error);
        REQUIRE((!admit(*space.pack, digest) && error == (form.movie ? "movie_family_screen_space: vs-main" : "leader_family_vertex_variant: vs-main")));
        const auto slots = partsFor(form, { .pixelSlots = { 1 } });
        UNSCOPED_INFO(name + " refuses a PS whose slots are not 0..n-1: " + error);
        REQUIRE((!admit(*slots.pack, digest) && error == name + "_family_texture_slot: ps-main"));
        // Variants of another table do not matter while every signature has one of the pair's own.
        const auto wide = partsFor(form, { .extraTable = true });
        UNSCOPED_INFO(name + " admits a pixel stage that also has a wider table: " + error);
        REQUIRE(admit(*wide.pack, digest));
        // A variant of the pair's table with another signature does not stand in for one it lacks.
        auto inputs             = form;
        inputs.psInputs         = 2;
        const auto inputsDigest = form.movie ? MovieMicrocodeWordDigest(psCode(inputs)) : digestOf(inputs);
        const auto signature    = partsFor(inputs, { .extraTable = true, .ownSignatureOnly = true });
        UNSCOPED_INFO(name + " refuses a signature that only another table serves: " + error);
        REQUIRE((!admit(*signature.pack, inputsDigest) && error == name + "_family_texture_binding: vs-main"));
        const auto sameSignature = partsFor(inputs, { .extraTable = true });
        UNSCOPED_INFO(name + " admits it once the pair's table serves every signature: " + error);
        REQUIRE(admit(*sameSignature.pack, inputsDigest));
        // A pair whose wrapper variants or pixel variants lack its texture bindings would refuse every draw.
        // (The pack loader itself refuses a pixel variant whose bindings differ from its textures.)
        for (const auto& [what, options] : { std::pair<const char*, PackOptions>{ "vertex", { .badVertexBindings = true } } })
        {
            const auto bindings = partsFor(form, options);
            UNSCOPED_INFO(name + " refuses a pair whose " + what + " variants lack its bindings: " + error);
            REQUIRE((!admit(*bindings.pack, digest) && error == name + "_family_texture_binding: vs-main"));
            auto       memory = memoryFor(form);
            const auto out    = callFamily(form, bindings.pack, memory);
            UNSCOPED_INFO("and such a pack refuses its draw, as admission said it would: " + out.detail);
            REQUIRE((out.result == NativeDrawFamilyResult::Refused && out.detail.find("texture_binding_variant_missing") != std::string::npos));
        }
    }
    const auto        movie  = movieForm();
    const auto        parts  = partsFor(movie);
    const std::string absent = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    UNSCOPED_INFO("the movie refuses a pixel stage the pack lacks: " + error);
    REQUIRE((!AdmitMovieCorpusFamily(*parts.pack, absent, summary, error) && error == "movie_family_pixel: 0123456789abcdef"));

    // The registered movie admission pins the real pixel words; the leader's takes the pack's stages.
    NativeDrawFamily family;
    FakeMemory       memory;
    const auto       moviePack = MovieDrawFamily();
    REQUIRE(moviePack.admitPack);
    UNSCOPED_INFO("the movie registration refuses a pack that lacks its real stage: " + error);
    REQUIRE((!moviePack.admitPack(parts.pack, readerFor(memory), family, summary, error) && error == "movie_family_pixel: " + std::string(kMoviePixelWordDigest.substr(0, 16)) && !family));
    // The leader's pins every pair the catalog served: 22 leader pairs and the 2 band pairs of the menu directory.
    const auto leaderPack = LeaderDrawFamily();
    REQUIRE(leaderPack.admitPack);
    const auto leaderParts = partsFor(bodyForm());
    UNSCOPED_INFO("the leader registration refuses a pack that lacks the catalog's pairs: " + error);
    REQUIRE((!leaderPack.admitPack(leaderParts.pack, readerFor(memory), family, summary, error) && error == "leader_family_pixel: " + std::string(kLeaderPixelWordDigests[0].substr(0, 16)) && !family));
    REQUIRE((kLeaderPixelWordDigests.size() == 24 && std::set<std::string_view>(kLeaderPixelWordDigests.begin(), kLeaderPixelWordDigests.end()).size() == 24));
    // A pack holding every required stage is admitted; with one required digest absent, that one alone is named.
    const auto               fullForm = bodyForm();
    const std::size_t        total    = kLeaderPixelWordDigests.size();
    std::vector<std::string> required{ digestOf(fullForm) };
    for (std::size_t n = 1; n < total; ++n)
        required.push_back(IndexedBufferMicrocodeWordDigest(extraPixelWords(fullForm, n)));
    const std::vector<std::string_view> all(required.begin(), required.end());
    const auto                          full = partsFor(fullForm, { .extraPixels = total - 1 });
    UNSCOPED_INFO("a pack with every required pixel stage is admitted: " + error);
    REQUIRE(AdmitLeaderCorpusFamily(*full.pack, all, summary, error));
    for (const std::size_t omitted : { std::size_t(0), total - 2, total - 1 })
    {
        auto digests     = all;
        digests[omitted] = std::string_view(absent);
        UNSCOPED_INFO("a required digest the pack lacks is named: " + error);
        REQUIRE((!AdmitLeaderCorpusFamily(*full.pack, digests, summary, error) && error == "leader_family_pixel: " + absent.substr(0, 16)));
    }
    UNSCOPED_INFO("the leader registration refuses a pack without its manifest: " + error);
    family = nullptr;
    REQUIRE((!leaderPack.admitPack(parts.pack, readerFor(memory), family, summary, error) && error == "leader_family_missing" && !family));
}

// The pixel interface words, the VS linkage lists and the VS literal table are read on the corpus route
// alone.
Form withInputs(Form form)
{
    form.psInputs = 2;
    return form;
}

void reads()
{
    for (const auto& form : { withInputs(bodyForm()), withInputs(movieForm()) })
    {
        const auto parts = partsFor(form);
        for (const bool corpus : { false, true })
        {
            auto              memory = memoryFor(form);
            const std::size_t base = 36 + fetched(form).size() * 4, vertexSize = corpus ? base + 2 * 4 + 4 : base;
            Bytes             pixelMetadata, vertexMetadata, literals;
            if (form.movie)
            {
                const auto inputs = readMovie(form, memory, corpus);
                pixelMetadata.assign(inputs.pixelMetadata.begin(), inputs.pixelMetadata.end());
                vertexMetadata.assign(inputs.vertexMetadata.begin(), inputs.vertexMetadata.end());
                literals.assign(inputs.vertexLiterals.begin(), inputs.vertexLiterals.end());
            }
            else
            {
                const auto inputs = readLeader(form, parts, memory, corpus);
                pixelMetadata.assign(inputs.pixelMetadata.begin(), inputs.pixelMetadata.end());
                vertexMetadata.assign(inputs.vertexMetadata.begin(), inputs.vertexMetadata.end());
                literals.assign(inputs.vertexLiterals.begin(), inputs.vertexLiterals.end());
            }
            UNSCOPED_INFO(form.family + (corpus ? " corpus" : " catalog") + " read extents");
            REQUIRE((pixelMetadata.size() == (corpus ? 40U : 32U) && vertexMetadata.size() == vertexSize));
            if (corpus)
                REQUIRE((word(pixelMetadata, 32) == 0x11110000));
            // The table is captured in the same pass as the code, for the corpus route.
            UNSCOPED_INFO(form.family + (corpus ? " corpus" : " catalog") + " literal table capture");
            REQUIRE(literals.size() == (corpus ? (form.movie ? 32U : 40U) : 0U));
        }
    }
    // A pixel metadata object that ends at its header is still read by the catalog route and refused by the corpus route.
    for (const auto& base : { withInputs(bodyForm()), withInputs(movieForm()) })
    {
        const auto parts = partsFor(base);
        for (const bool corpus : { false, true })
        {
            auto memory = memoryFor(base);
            memory.At(kPs + 0x100 + 40, false).resize(32);
            std::string error;
            bool        read = false;
            std::size_t size = 0;
            if (base.movie)
            {
                MovieDrawInputs inputs;
                read = ReadMovieDrawInputs(submissionFor(base), readerFor(memory), inputs, error, MovieMicrocodeWordDigest(psCode(base)), corpus) && inputs.inputsComplete;
                size = inputs.pixelMetadata.size();
            }
            else
            {
                IndexedBufferDrawInputs inputs;
                const auto              shaders = LeaderCorpusPixelShaders(*parts.pack, parts.family);
                read                            = ReadIndexedBufferDrawInputs(submissionFor(base), readerFor(memory), shaders, inputs, error, IndexedBufferForm::Leader, {}, {}, corpus) && inputs.inputsComplete;
                size                            = inputs.pixelMetadata.size();
            }
            UNSCOPED_INFO(base.family + (corpus ? " corpus" : " catalog") + " read of a short pixel metadata object: " + error);
            if (corpus)
                REQUIRE(!read);
            else
                REQUIRE((read && size == 32));
            if (corpus)
                REQUIRE(error == (base.movie ? "movie_pixel_metadata_extent" : "indexed_buffer_pixel_metadata_extent"));
        }
    }
    // A short VS literal table is refused on the corpus route and ignored by the catalog's.
    for (const auto& base : { bodyForm(), movieForm() })
    {
        const auto parts = partsFor(base);
        for (const bool corpus : { false, true })
        {
            auto memory = memoryFor(base);
            put(memory.At(kVs + 0x200 + 872, false), 16, 400);
            std::string error;
            bool        read = false;
            if (base.movie)
            {
                MovieDrawInputs inputs;
                read = ReadMovieDrawInputs(submissionFor(base), readerFor(memory), inputs, error, MovieMicrocodeWordDigest(psCode(base)), corpus) && inputs.inputsComplete;
            }
            else
            {
                IndexedBufferDrawInputs inputs;
                const auto              shaders = LeaderCorpusPixelShaders(*parts.pack, parts.family);
                read                            = ReadIndexedBufferDrawInputs(submissionFor(base), readerFor(memory), shaders, inputs, error, IndexedBufferForm::Leader, {}, {}, corpus) && inputs.inputsComplete;
            }
            UNSCOPED_INFO(base.family + (corpus ? " corpus" : " catalog") + " read of a short VS literal table: " + error);
            if (corpus)
                REQUIRE(!read);
        }
    }
}

// A read the corpus route depends on that comes back short is refused by the reader, not left to the
// stale check; the catalog route never made those reads whole.
void shortReads()
{
    for (const auto& form : { bodyForm(), movieForm() })
    {
        const auto parts = partsFor(form);

        struct Case
        {
            const char*   what;
            std::uint64_t address, size;
            const char*   leaderCode;
            const char*   movieCode;
        };

        const std::uint64_t metadata = 36 + fetched(form).size() * 4;
        for (const auto& held : { Case{ "VS literal table", kVs + 0x200 + 872, form.movie ? 32U : 40U, "indexed_buffer_literal_table_extent", "movie_literal_table_extent" },
                                  Case{ "VS metadata", kVs + 0x100 + 872, metadata, "indexed_buffer_vertex_metadata_extent", "movie_vertex_metadata_extent" },
                                  Case{ "fetch records", kVs + 0x100 + 872 + 36, fetched(form).size() * 4, "indexed_buffer_fetch_record_extent", "movie_fetch_record_extent" },
                                  Case{ "fetch templates", kVs + 68, fetched(form).size() * 12, "indexed_buffer_fetch_record_extent", "movie_fetch_record_extent" } })
            for (const bool corpus : { false, true })
            {
                auto       memory    = memoryFor(form);
                ReadMemory shortRead = [&](std::uint64_t address, std::uint64_t size, bool physical)
                {
                    auto bytes = memory.Read(address, size, physical);
                    if (!physical && address == held.address && size == held.size)
                        bytes.resize(bytes.size() - 4);
                    return bytes;
                };
                std::string error;
                bool        read = false;
                if (form.movie)
                {
                    MovieDrawInputs inputs;
                    read = ReadMovieDrawInputs(submissionFor(form), shortRead, inputs, error, MovieMicrocodeWordDigest(psCode(form)), corpus) && inputs.inputsComplete;
                }
                else
                {
                    IndexedBufferDrawInputs inputs;
                    const auto              shaders = LeaderCorpusPixelShaders(*parts.pack, parts.family);
                    read                            = ReadIndexedBufferDrawInputs(submissionFor(form), shortRead, shaders, inputs, error, IndexedBufferForm::Leader, {}, {}, corpus) && inputs.inputsComplete;
                }
                UNSCOPED_INFO(form.family + (corpus ? " corpus" : " catalog") + " read with a short " + held.what + ": " + error);
                if (corpus)
                    REQUIRE((!read && error == (form.movie ? held.movieCode : held.leaderCode)));
                else
                    REQUIRE(read);
            }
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
    const auto at     = 36 + fetched(form).size() * 4;
    auto       memory = memoryFor(form);
    const auto build  = [&](FakeMemory& held, const IdentityEdit& edit)
    {
        return form.movie ? buildMovieDirect(form, parts, held, edit) : buildLeaderDirect(form, parts, held, edit);
    };
    const auto fresh = build(memory, {});
    UNSCOPED_INFO("the unchanged linkage builds: " + fresh.detail);
    REQUIRE(fresh.built);
    for (const auto& [name, offset, mask] : { std::tuple<const char*, std::size_t, std::uint8_t>{ "an interpolator word", at + 3, 0x02 }, { "its list", at + 2 * 4 + 3, 0x01 } })
    {
        auto       held = memoryFor(form);
        const auto out  = build(held, [&](CorpusVertexIdentity& identity)
                                {
                                   identity.vertexMetadata[offset] ^= mask;
                                });
        UNSCOPED_INFO(std::string("a changed ") + name + " is stale: " + out.detail);
        REQUIRE((!out.built && out.detail == form.family + "_corpus_identity_stale"));
    }
}

// An input that is no candidate has neither a route nor a refusal.
void foreign()
{
    const auto                       form  = bodyForm();
    const auto                       parts = partsFor(form);
    DirectBuild                      result;
    const NativeCorpusIdentitySource source = [&](CorpusVertexIdentity&, std::string&)
    {
        ++result.identityReads;
        return false;
    };
    const IndexedBufferDrawInputs leaderInputs;
    UNSCOPED_INFO("a non-candidate leader is not mine");
    REQUIRE((!BuildLeaderCorpusDraw(leaderInputs, source, *parts.pack, parts.family, result.recipe, result.detail) && result.detail.empty() && result.identityReads == 0));
    const MovieDrawInputs movieInputs;
    UNSCOPED_INFO("a non-candidate movie is not mine");
    MovieTextureCache cache;
    REQUIRE((!BuildMovieCorpusDraw(movieInputs, source, *parts.pack, parts.family, result.recipe, result.detail, cache) && result.detail.empty() && result.identityReads == 0));
    // A draw whose pixel stage is none of the family's is not mine either, and an ambiguous one is refused.
    FakeMemory memory;
    UNSCOPED_INFO("a pack without the family cannot make it");
    REQUIRE_THROWS(MakeLeaderCorpusDrawFamily(readerFor(memory), partsFor(movieForm()).pack));
    REQUIRE_THROWS(MakeMovieCorpusDrawFamily(readerFor(memory), parts.pack));
    // A leader draw of another pixel shader reads no further and has no route.
    auto other = memoryFor(form);
    put(other.At(kPsResource, true), 8, 0x99);
    const auto outcome = callFamily(form, parts.pack, other);
    UNSCOPED_INFO("a draw of another pixel shader has no route: " + outcome.detail);
    REQUIRE((outcome.result == NativeDrawFamilyResult::NotMine && outcome.detail.empty()));
}

// The leader band's draws come from the backdrop's call site; the leader family serves them, and no
// earlier family takes or refuses them.
// The leader pack with mesh and menu manifests beside it, which those families need to be made.
Parts partsWithNeighbours(const Form& form)
{
    const auto root = writePack(form);
    for (const std::string name : { "mesh", "menu" })
        corpus_fixture::writeText(root / name / "family.toml", "schema_version = 1\nfamily = \"" + name + "\"\ncontract = \"" + name + ".corpus.v1\"\nstages = [\"vs-main\", \"ps-main\"]\n");
    corpus_fixture::writeText(root / "pack.toml", corpus_fixture::packToml("[\"vs-main\", \"ps-main\"]", "[\"leader\", \"mesh\", \"menu\"]"));
    Parts parts;
    parts.pack   = loadPack(root);
    parts.family = *parts.pack->FindFamily(form.family);
    return parts;
}

void bandRouting()
{
    const auto band       = bandForm();
    const auto parts      = partsWithNeighbours(band);
    const auto bandDigest = digestOf(band);
    const auto family     = [&](const ReadMemory& read, const std::shared_ptr<const NativeCorpusPack>& pack)
    {
        const std::array<std::string_view, 1> only{ std::string_view(bandDigest) };
        return MakeLeaderCorpusDrawFamily(read, pack, only);
    };
    {
        auto                   memory = memoryFor(band);
        const auto             read   = readerFor(memory);
        const auto             leader = family(read, parts.pack);
        NativeDrawReplayRecipe recipe;
        std::string            detail;
        UNSCOPED_INFO("the leader family builds the band draw: " + detail);
        REQUIRE((leader(submissionFor(band), recipe, detail) == NativeDrawFamilyResult::Built && detail.empty()));
        // The same draw from the leader's own call site builds too, as the same recipe.
        auto world                         = band;
        world.band                         = false;
        auto                   worldMemory = memoryFor(world);
        NativeDrawReplayRecipe worldRecipe;
        const auto             worldFamily = family(readerFor(worldMemory), parts.pack);
        REQUIRE(worldFamily(submissionFor(world), worldRecipe, detail) == NativeDrawFamilyResult::Built);
        REQUIRE((recipe.vertexShaderHash == worldRecipe.vertexShaderHash && recipe.pixelShaderHash == worldRecipe.pixelShaderHash && recipe.indexCount == worldRecipe.indexCount));
        // Inside the Z prepass bracket the draw is left to the scene family.
        for (auto& region : worldMemory.regions)
            if (!region.physical && region.address == kG)
                region.bytes[0x2ABC] |= 0x40;
        NativeDrawReplayRecipe bracketed;
        detail            = "stale";
        const auto result = family(readerFor(worldMemory), parts.pack)(submissionFor(world), bracketed, detail);
        UNSCOPED_INFO("a bracketed leader draw is not the leader family's: " + detail);
        REQUIRE((result == NativeDrawFamilyResult::NotMine && detail.empty()));
    }
    // The registry order puts the mesh and menu families, whose reader shares the band's call site, before the leader
    // and the scene family, which also accepts that call site, after it.
    std::vector<std::string_view> names;
    for (const auto& registration : NativeDrawFamilyRegistry())
        names.push_back(registration.directory);
    const std::vector<std::string_view> order{ "panel", "label", "gfx", "mesh", "menu", "leader", "movie", "scene" };
    UNSCOPED_INFO("the registry order");
    REQUIRE(names == order);

    // Mesh and menu families, each with its own digest, in front of the leader family: the band draw
    // is not theirs and reaches the leader family unchanged.
    auto mesh     = bodyForm();
    mesh.family   = "mesh";
    mesh.psWord   = 0x0A0A;
    mesh.textures = { leaderFetch(xenos::TextureFormat::k_DXT1, false, 128, 7, kFlat, kFlatMips) };
    mesh.cubes    = { false };
    mesh.elements.resize(2);
    auto                   memory     = memoryFor(band);
    const auto             read       = readerFor(memory);
    const auto             menuDigest = digestOf(mesh);
    const auto             composed   = ComposeNativeDrawFamilies({ MakeSceneMeshCorpusDrawFamily(read, parts.pack, menuDigest), MakeSceneMenuCorpusDrawFamily(read, parts.pack, menuDigest), family(read, parts.pack) });
    NativeDrawReplayRecipe recipe;
    std::string            detail;
    UNSCOPED_INFO("a band draw passes the mesh and menu families to the leader family: " + detail);
    REQUIRE((composed(submissionFor(band), recipe, detail) && detail.empty() && recipe.textureMask == 3));
    // Without the leader family nothing serves it: the scene family is the only later claimant, and it
    // refuses what is not its own.
    const auto             without = ComposeNativeDrawFamilies({ MakeSceneMeshCorpusDrawFamily(read, parts.pack, menuDigest), MakeSceneMenuCorpusDrawFamily(read, parts.pack, menuDigest) });
    NativeDrawReplayRecipe none;
    detail.clear();
    UNSCOPED_INFO("without the leader family the band draw has no route: " + detail);
    REQUIRE((!without(submissionFor(band), none, detail) && detail.empty()));
}

// With no claim scope a leader build marks neither the viewport nor the register blocks; and the
// leader reader's shader reads are the ones the fast table journals and compares for a claimed draw.
void claimGate()
{
    for (const auto& form : { bodyForm(), bandForm() })
    {
        const auto parts  = partsFor(form);
        auto       memory = memoryFor(form);
        {
            ShadowReadScope scope(true);
            const auto      out = callFamily(form, parts.pack, memory);
            UNSCOPED_INFO(form.family + " builds with no claim scope: " + out.detail);
            REQUIRE(out.result == NativeDrawFamilyResult::Built);
            UNSCOPED_INFO("an unclaimed leader build marks no viewport word");
            REQUIRE(!scope.Reads().Has(0x3168));
            ShadowReadSet blocks;
            MarkGuestDrawRegisterReads(blocks, kFoldedShadowWords);
            std::size_t marked = 0;
            for (std::size_t offset = 0; offset < kShadowBytes; offset += 4)
                marked += blocks.Has(offset) && scope.Reads().Has(offset);
            UNSCOPED_INFO("an unclaimed leader build does not mark the register blocks");
            REQUIRE(marked < blocks.Count());
        }
        const auto inputs   = readLeader(form, parts, memory);
        const auto identity = identityOf(memory);
        UNSCOPED_INFO(form.family + " draw: the fast table's reread of the shader objects is the reader's");
        REQUIRE(SceneShaderReadsMatch(readerFor(memory), inputs, identity));
    }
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

// With the build profile on, each built leader draw counts the bytes it read and the class of its
// content, and a sampled build splits its time by stage; with it off nothing is counted.
void buildProfile()
{
    const auto form  = bodyForm();
    const auto parts = partsFor(form);
    SetLeaderBuildProfile(true);
    TakeLeaderBuildCounts();
    auto       memory = memoryFor(form);
    const auto first  = buildLeaderDirect(form, parts, memory);
    REQUIRE(first.built);
    const auto again = buildLeaderDirect(form, parts, memory);
    REQUIRE(again.built);
    memory.At(kVertices, true)[0] ^= 0x10;
    REQUIRE(buildLeaderDirect(form, parts, memory).built);
    memory.At(kVertices, true)[0] ^= 0x10;
    REQUIRE(buildLeaderDirect(form, parts, memory).built);
    const auto counts = TakeLeaderBuildCounts();
    UNSCOPED_INFO("every build is counted, and each produced a recipe");
    REQUIRE((counts.builds == 4 && counts.built == 4));
    UNSCOPED_INFO("the first content is new, the repeat is the same bytes at the same address, a changed stream is a change and the restored stream is content seen before");
    REQUIRE((counts.unseen == 1 && counts.sameAddress == 1 && counts.changed == 1 && counts.recurred == 1));
    const auto indexBytes  = std::uint64_t(first.recipe.indexSpan().size()) * 2;
    const auto streamBytes = memory.At(kVertices, true).size();
    UNSCOPED_INFO("the bytes read are the draw's index and stream sizes, each hashed once per build");
    REQUIRE((counts.indexBytes == 4 * indexBytes && counts.vertexBytes == 4 * streamBytes && counts.hashedBytes == 4 * (indexBytes + streamBytes)));
    UNSCOPED_INFO("every kLeaderBuildSampleEvery-th build is timed, with its conversions counted");
    REQUIRE((counts.samples == 1 && counts.indices == first.recipe.indexSpan().size() && counts.vertices * first.recipe.vertexStrideBytes == first.recipe.vertexBytes().size()));
    UNSCOPED_INFO("the sampled build's stages add up to some time, mostly in the recipe");
    REQUIRE((std::ranges::any_of(counts.stageNanoseconds, [](std::uint64_t nanoseconds)
                                 {
                                     return nanoseconds != 0;
                                 }) &&
             counts.vertexNanoseconds <= counts.stageNanoseconds[static_cast<std::size_t>(LeaderBuildStage::Recipe)]));
    const auto text = FormatLeaderBuildCounts(counts);
    UNSCOPED_INFO("the counts format as fields: " + text);
    REQUIRE((text.contains(" builds=4 ") && text.contains(" content_same=1 ") && text.contains(" recipe_us=")));
    UNSCOPED_INFO("counts taken are cleared");
    REQUIRE(TakeLeaderBuildCounts().builds == 0);
    SetLeaderBuildProfile(false);
    REQUIRE(buildLeaderDirect(form, parts, memory).built);
    const auto off = TakeLeaderBuildCounts();
    UNSCOPED_INFO("with the profile off a build counts nothing");
    REQUIRE((off.builds == 0 && off.built == 0 && off.hashedBytes == 0 && FormatLeaderBuildCounts(off).empty()));
}

// The guest recreates a leader's buffers at new addresses with the bytes they had.
void relocateBuffers(FakeMemory& memory, std::uint32_t offset)
{
    for (auto& region : memory.regions)
        if (region.physical && (region.address == kVertices || region.address == kIndices))
            region.address += offset;
    put(memory.At(kG, false), 0x778, (kVertices + offset) | 3);
    put(memory.At(kIndexBuffer, false), 24, kIndices + offset);
}

// A stream longer than the vertices its indices reach.
void padStream(FakeMemory& memory, std::size_t extra)
{
    auto& vertices = memory.At(kVertices, true);
    vertices.resize(vertices.size() + extra, 0x5A);
    put(memory.At(kG, false), 0x77C, (std::uint32_t(vertices.size()) / 4) << 2 | 2);
}

// With content reuse on, a build takes an equal build's decoded payloads and nothing else, so its
// recipe is the fresh build's; only equal geometry inputs reuse.
void contentReuse()
{
    const auto form  = bodyForm();
    const auto parts = partsFor(form);

    struct Case
    {
        std::string                what;
        FakeMemory                 memory;
        bool                       reuses = false;
        std::optional<DirectBuild> fresh;
    };

    NativeTextureMemoryRanges ranges;
    {
        std::string error;
        REQUIRE(GetNativeTextureMemoryRanges(form.textures[0], ranges, error));
    }
    std::vector<Case> cases;
    const auto        add = [&](std::string what, bool reuses, const std::function<void(FakeMemory&)>& change)
    {
        auto memory = memoryFor(form);
        padStream(memory, 64);
        change(memory);
        cases.push_back({ std::move(what), std::move(memory), reuses, std::nullopt });
    };
    add("the first build", false, [](FakeMemory&)
        {
        });
    add("buffers recreated at new addresses with equal bytes", true, [](FakeMemory& memory)
        {
            relocateBuffers(memory, 0x10000);
        });
    add("a byte changed past the vertices the indices reach", true, [](FakeMemory& memory)
        {
            memory.At(kVertices, true).back() ^= 0x10;
        });
    add("a byte changed in the stream", false, [](FakeMemory& memory)
        {
            memory.At(kVertices, true)[0] ^= 0x10;
        });
    add("an index changed", false, [](FakeMemory& memory)
        {
            memory.At(kIndices, true)[3] = 3;
        });
    add("a texture changed", true, [&](FakeMemory& memory)
        {
            memory.At(ranges.base.address, true)[0] ^= 0x10;
        });
    add("a shader constant changed", true, [](FakeMemory& memory)
        {
            memory.At(kG, false)[0x784] ^= 0x10;
        });
    add("the changed stream at new addresses", true, [](FakeMemory& memory)
        {
            relocateBuffers(memory, 0x20000);
            memory.At(kVertices + 0x20000, true)[0] ^= 0x10;
        });

    SetLeaderContentReuse(false);
    TakeLeaderBuildCounts();
    for (auto& entry : cases)
    {
        entry.fresh = buildLeaderDirect(form, parts, entry.memory);
        UNSCOPED_INFO(entry.what);
        REQUIRE(entry.fresh->built);
    }
    {
        const auto off = TakeLeaderBuildCounts();
        UNSCOPED_INFO("with the option off nothing is looked up or kept");
        REQUIRE((!off.contentReuse && off.geometry.lookups == 0 && off.geometry.entries == 0 && FormatLeaderBuildCounts(off).empty()));
    }
    UNSCOPED_INFO("a changed stream, index, texture and constant each alter the recipe");
    for (const std::size_t changed : { std::size_t(3), std::size_t(4), std::size_t(5), std::size_t(6) })
        REQUIRE(NativeRecipeDifference(cases[0].fresh->recipe, cases[changed].fresh->recipe) != nullptr);

    SetLeaderContentReuse(true);
    std::shared_ptr<const std::vector<std::uint8_t>> kept;
    std::uint64_t                                    mismatches = 0, compared = 0;
    for (auto& entry : cases)
    {
        const auto built = buildLeaderDirect(form, parts, entry.memory);
        UNSCOPED_INFO(entry.what);
        REQUIRE(built.built);
        const auto counts = TakeLeaderBuildCounts().geometry;
        mismatches += counts.mismatches;
        compared += counts.bytesCompared;
        UNSCOPED_INFO(entry.what + ": it looks up once and reuses only for equal geometry inputs");
        REQUIRE((counts.lookups == 1 && counts.reuses == (entry.reuses ? 1U : 0U)));
        UNSCOPED_INFO(entry.what + ": the recipe is the fresh build's");
        REQUIRE(NativeRecipeDifference(built.recipe, entry.fresh->recipe) == nullptr);
        UNSCOPED_INFO(entry.what + ": only a build that decoded adds an entry");
        REQUIRE(counts.inserts == (entry.reuses ? 0U : 1U));
        if (!entry.reuses)
        {
            UNSCOPED_INFO(entry.what + ": a build that decoded keeps its own payloads");
            REQUIRE((!built.recipe.sharedVertexData && !built.recipe.sharedIndices && !built.recipe.vertexData.empty() && !built.recipe.indices.empty()));
            continue;
        }
        UNSCOPED_INFO(entry.what + ": a reused recipe shares the kept payloads");
        REQUIRE((built.recipe.sharedVertexData && built.recipe.sharedIndices && built.recipe.vertexData.empty() && built.recipe.indices.empty()));
        if (!kept)
            kept = built.recipe.sharedVertexData;
        if (!entry.what.starts_with("the changed stream"))
        {
            UNSCOPED_INFO(entry.what + ": the first build's entry answers");
            REQUIRE(built.recipe.sharedVertexData == kept);
        }
    }
    UNSCOPED_INFO("a changed stream matched the first entry's index bytes, and its prefix hash told it apart");
    REQUIRE((mismatches == 0 && compared > 0));
    SetLeaderContentReuse(false);
    REQUIRE(TakeLeaderBuildCounts().geometry.entries == 0);
}

struct StoreInput
{
    Bytes                         index, stream;
    NativeGameplayDecodedGeometry geometry;
    LeaderGeometryQuery           query;
};

// Two vertices of stride 8 reached by the indices 0, 1, 0, in a stream and index bytes tagged by `tag`.
std::unique_ptr<StoreInput> storeInput(std::uint8_t tag, std::span<const NativeGameplayVertexAttribute> attributes, std::optional<std::uint8_t> streamTag = std::nullopt, std::uint32_t rounding = 0)
{
    auto input   = std::make_unique<StoreInput>();
    input->index = { 0, 0, 0, 1, 0, tag };
    input->stream.assign(16, streamTag.value_or(tag));
    input->geometry.indices  = std::make_shared<const NativeDrawReplayIndices>(std::vector<std::uint32_t>{ 0, 1, 0 });
    input->geometry.vertices = std::make_shared<const std::vector<std::uint8_t>>(32, streamTag.value_or(tag));
    input->query             = { {}, attributes, rounding, input->index, input->stream };
    return input;
}

// A companion for the store's tests: `tag` is what an equal one replaces.
struct TestCompanion final : LeaderCompanion
{
    TestCompanion(std::uint64_t key, std::size_t held, int tag, std::vector<LeaderRetained> shared = {})
    : LeaderCompanion(key)
    , held(held)
    , tag(tag)
    , shared(std::move(shared))
    {
    }

    void Retained(std::vector<LeaderRetained>& retained) const override
    {
        retained = shared;
    }

    std::size_t Bytes() const noexcept override
    {
        return held;
    }

    bool Replaces(const LeaderCompanion& kept) const noexcept override
    {
        const auto* other = dynamic_cast<const TestCompanion*>(&kept);
        return other && other->tag == tag;
    }

    std::size_t                 held;
    int                         tag;
    std::vector<LeaderRetained> shared;
};

std::shared_ptr<const LeaderCompanion> kept(std::uint64_t key, std::size_t held, int tag, std::vector<LeaderRetained> shared = {})
{
    return std::make_shared<const TestCompanion>(key, held, tag, std::move(shared));
}

// The store drops its least recently found entry at its entry bound; bytes it counts limit nothing; payloads a recipe holds
// stay valid across the eviction, and an entry never matches on a shorter stream.
void geometryStoreBounds()
{
    const std::array<NativeGameplayVertexAttribute, 1> attributes{ { { 95, 8, 0, 37, true, false } } };
    const auto                                         a = storeInput(1, attributes), b = storeInput(2, attributes), c = storeInput(3, attributes);
    NativeGameplayDecodedGeometry                      found;
    {
        LeaderGeometryStore store(2);
        store.Insert(a->query, a->geometry);
        store.Insert(a->query, a->geometry);
        store.Insert(b->query, b->geometry);
        UNSCOPED_INFO("an equal insert refreshes the entry and adds none");
        REQUIRE(store.Take().inserts == 2);
        REQUIRE(store.Find(b->query, found));
        const auto held = found;
        REQUIRE(store.Find(a->query, found));
        UNSCOPED_INFO("a find that follows another's makes the first entry the least recently found");
        store.Insert(c->query, c->geometry);
        const auto counts = store.Take();
        REQUIRE((counts.entries == 2 && counts.evictions == 1 && counts.reuses == 2));
        REQUIRE((store.Find(a->query, found) && store.Find(c->query, found) && !store.Find(b->query, found)));
        UNSCOPED_INFO("a recipe's payloads outlive the entry that held them");
        REQUIRE((held.vertices && held.indices && *held.vertices == *b->geometry.vertices && held.indices->Values().size() == 3));
    }
    std::size_t entryBytes = 0;
    {
        LeaderGeometryStore sizing;
        sizing.Insert(a->query, a->geometry);
        entryBytes = sizing.Take().bytes;
        UNSCOPED_INFO("an entry counts its copies and payloads");
        REQUIRE(entryBytes > a->index.size() + a->stream.size() + a->geometry.vertices->size());
    }
    {
        LeaderGeometryStore store;
        store.Insert(a->query, a->geometry);
        auto shorter   = a->query;
        shorter.stream = shorter.stream.first(8);
        auto other     = a->query;
        auto changed   = a->stream;
        changed[3] ^= 1;
        other.stream = changed;
        UNSCOPED_INFO("a stream that lacks bytes the decode reads, or differs in them, finds nothing");
        REQUIRE((!store.Find(shorter, found) && !store.Find(other, found) && store.Find(a->query, found)));
        UNSCOPED_INFO("an insert whose stream is shorter than the indices reach is refused");
        store.Insert(shorter, a->geometry);
        REQUIRE(store.Take().entries == 1);
    }
    // One index buffer under many poses: a lookup hashes the index bytes and the reached stream once, and
    // compares the index bytes once and the one stream prefix whose hash is equal.
    {
        LeaderGeometryStore                      store;
        std::vector<std::unique_ptr<StoreInput>> poses;
        for (std::uint8_t pose = 1; pose <= 5; ++pose)
        {
            poses.push_back(storeInput(7, attributes, pose));
            store.Insert(poses.back()->query, poses.back()->geometry);
        }
        store.Take();
        REQUIRE(store.Find(poses[2]->query, found));
        UNSCOPED_INFO("the entry found holds the payloads of its own pose");
        REQUIRE(found.vertices == poses[2]->geometry.vertices);
        const auto counts = store.Take();
        UNSCOPED_INFO("a reuse hashes the index bytes and the prefix and compares each once, whatever the poses kept");
        REQUIRE((counts.lookups == 1 && counts.reuses == 1 && counts.mismatches == 0 && counts.bytesHashed == poses[2]->index.size() + 16 && counts.bytesCompared == poses[2]->index.size() + 16));
        const auto unseen = storeInput(7, attributes, 9);
        REQUIRE(!store.Find(unseen->query, found));
        const auto missed = store.Take();
        UNSCOPED_INFO("a miss on a new pose hashes the index bytes and the prefix once and compares the index bytes once");
        REQUIRE((missed.mismatches == 0 && missed.bytesHashed == unseen->index.size() + 16 && missed.bytesCompared == unseen->index.size()));
        const auto other = storeInput(8, attributes, 1);
        REQUIRE(!store.Find(other->query, found));
        const auto none = store.Take();
        UNSCOPED_INFO("a miss on other index bytes hashes them and compares nothing");
        REQUIRE((none.bytesHashed == other->index.size() && none.bytesCompared == 0));
    }
    // The rounding mode the decode ran under is part of the key.
    {
        LeaderGeometryStore store;
        const auto          nearest = storeInput(1, attributes, std::nullopt, 0), upward = storeInput(1, attributes, std::nullopt, 0x4000);
        store.Insert(nearest->query, nearest->geometry);
        UNSCOPED_INFO("equal bytes under another rounding mode find nothing");
        REQUIRE((!store.Find(upward->query, found) && store.Find(nearest->query, found)));
        upward->geometry.vertices = std::make_shared<const std::vector<std::uint8_t>>(32, 0x77);
        store.Insert(upward->query, upward->geometry);
        UNSCOPED_INFO("each mode keeps its own entry and finds its own payloads");
        REQUIRE((store.Take().entries == 2 && store.Find(upward->query, found) && found.vertices == upward->geometry.vertices && store.Find(nearest->query, found) && found.vertices == nearest->geometry.vertices));
    }
    // A closed store finds and keeps nothing, and closing empties it.
    {
        LeaderGeometryStore store;
        store.Insert(a->query, a->geometry);
        store.Enable(false);
        UNSCOPED_INFO("an insert after the store closed keeps nothing");
        store.Insert(a->query, a->geometry);
        REQUIRE((store.Take().entries == 0 && !store.Find(a->query, found)));
        store.Enable(true);
        store.Insert(a->query, a->geometry);
        REQUIRE((store.Take().entries == 1 && store.Find(a->query, found)));
    }
    // Retained buffers are hashed once for every user of them on the thread, and equal bytes in other buffers
    // are hashed again and found equal.
    {
        LeaderGeometryStore store;
        auto                input = storeInput(5, attributes);
        input->query.indexBuffer  = std::make_shared<const std::vector<std::uint8_t>>(input->index);
        input->query.streamBuffer = std::make_shared<const std::vector<std::uint8_t>>(input->stream);
        input->query.indexBytes   = *input->query.indexBuffer;
        input->query.stream       = *input->query.streamBuffer;
        store.Insert(input->query, input->geometry);
        const auto inserted = store.Take();
        UNSCOPED_INFO("the insert hashes the index bytes and the stream prefix once");
        REQUIRE(inserted.bytesHashed == input->index.size() + 16);
        REQUIRE(store.Find(input->query, found));
        UNSCOPED_INFO("a lookup of the same buffers hashes nothing, and compares the bytes it already holds copies of");
        const auto same = store.Take();
        REQUIRE((same.reuses == 1 && same.bytesHashed == 0));
        auto copy                = storeInput(5, attributes);
        copy->query.indexBuffer  = std::make_shared<const std::vector<std::uint8_t>>(copy->index);
        copy->query.streamBuffer = std::make_shared<const std::vector<std::uint8_t>>(copy->stream);
        copy->query.indexBytes   = *copy->query.indexBuffer;
        copy->query.stream       = *copy->query.streamBuffer;
        REQUIRE(store.Find(copy->query, found));
        const auto equal = store.Take();
        UNSCOPED_INFO("equal bytes in other buffers are hashed and compared, and found");
        REQUIRE((equal.reuses == 1 && equal.bytesHashed == copy->index.size() + 16 && equal.bytesCompared == copy->index.size() + 16));
    }
    // A lookup of content an eviction dropped counts as returned, one of new content does not.
    {
        LeaderGeometryStore store(1);
        store.Insert(a->query, a->geometry);
        store.Insert(b->query, b->geometry);
        store.Take();
        REQUIRE(!store.Find(a->query, found));
        UNSCOPED_INFO("the evicted entry returning is counted");
        REQUIRE(store.Take().returned == 1);
        REQUIRE(!store.Find(c->query, found));
        UNSCOPED_INFO("content never kept is not");
        REQUIRE(store.Take().returned == 0);
        store.Insert(a->query, a->geometry);
        UNSCOPED_INFO("the returned content is kept again and found");
        REQUIRE(store.Find(a->query, found));
    }
    // A companion is kept under its key, counted in the bytes of the store, replaced by an equal one, limited per
    // key and dropped with the option.
    {
        std::vector<std::shared_ptr<const LeaderCompanion>> companions;
        LeaderGeometryStore                                 store;
        store.Insert(a->query, a->geometry);
        const auto base = store.Take().bytes;
        UNSCOPED_INFO("a store that was not told to keep companions keeps none");
        REQUIRE((!store.HasCompanion(7) && !store.Attach(kept(7, 10, 1)) && store.Take().companions == 0));
        store.SetCompanions(true);
        UNSCOPED_INFO("a companion is kept under its key, and its bytes count with the store's");
        REQUIRE(store.Attach(kept(7, 1000, 1)));
        auto taken = store.Take();
        REQUIRE((store.HasCompanion(7) && !store.HasCompanion(8) && taken.attached == 1 && taken.companions == 1 && taken.companionBytes == 1000 && taken.bytes == base + 1000));
        REQUIRE((store.KeyState(7).present && !store.KeyState(8).seen));
        UNSCOPED_INFO("an equal one replaces the kept one");
        REQUIRE(store.Attach(kept(7, 1500, 1)));
        taken = store.Take();
        REQUIRE((taken.attached == 1 && taken.dropped == 1 && taken.droppedBy[std::size_t(LeaderDrop::Replaced)] == 1 && taken.companions == 1 && taken.companionBytes == 1500 && taken.bytes == base + 1500));
        UNSCOPED_INFO("past the key's limit the oldest goes");
        for (int which = 2; which <= 1 + int(kCompanionsPerKey); ++which)
            REQUIRE(store.Attach(kept(7, 100, which)));
        taken = store.Take();
        REQUIRE((taken.companions == kCompanionsPerKey && taken.dropped == 1 && taken.droppedBy[std::size_t(LeaderDrop::KeyLimit)] == 1 && taken.companionBytes == 100 * kCompanionsPerKey && taken.bytes == base + taken.companionBytes));
        store.FindCompanions(7, companions);
        UNSCOPED_INFO("a lookup finds the companions of the key in the order they were kept, and reads no content");
        REQUIRE((companions.size() == kCompanionsPerKey && static_cast<const TestCompanion&>(*companions.back()).tag == 1 + int(kCompanionsPerKey) && static_cast<const TestCompanion&>(*companions.front()).tag == 2));
        store.FindCompanions(8, companions);
        UNSCOPED_INFO("another key finds none");
        REQUIRE(companions.empty());
        UNSCOPED_INFO("a companion needs no entry: the entries a draw's bytes are found in are another lookup's");
        REQUIRE(store.Attach(kept(9, 10, 9)));
        store.DropCompanions();
        taken = store.Take();
        UNSCOPED_INFO("dropping the companions leaves the entry, and says why a key has none");
        REQUIRE((taken.companions == 0 && taken.companionBytes == 0 && taken.entries == 1 && taken.bytes == base && !store.HasCompanion(7) && store.Find(a->query, found)));
        REQUIRE((!store.KeyState(7).present && store.KeyState(7).seen && store.KeyState(7).last == LeaderDrop::Disabled));
        UNSCOPED_INFO("an Attach after the companions went off keeps none");
        store.SetCompanions(false);
        REQUIRE(!store.Attach(kept(7, 10, 1)));
    }
    // The store keeps no more companions than entries, and drops the least recently used first.
    {
        LeaderGeometryStore store(3);
        store.SetCompanions(true);
        std::vector<std::shared_ptr<const LeaderCompanion>> companions;
        for (std::uint64_t key = 1; key <= 3; ++key)
            REQUIRE(store.Attach(kept(key, 100, 1)));
        store.FindCompanions(1, companions);
        REQUIRE(companions.size() == 1);
        store.Use(companions.front());
        REQUIRE(store.Attach(kept(4, 100, 1)));
        const auto taken = store.Take();
        UNSCOPED_INFO("the companion not used since is the one that goes, and its key says it went for the number");
        REQUIRE((taken.companions == 3 && taken.droppedBy[std::size_t(LeaderDrop::Limit)] == 1 && store.HasCompanion(1) && !store.HasCompanion(2) && store.HasCompanion(3) && store.HasCompanion(4)));
        REQUIRE((store.KeyState(2).seen && store.KeyState(2).last == LeaderDrop::Limit));
    }
    // What companions retain is counted once while any keeps it, by whichever companion charges it first, and a
    // companion that retains one payload twice counts it once.
    {
        LeaderGeometryStore store;
        store.SetCompanions(true);
        store.Insert(a->query, a->geometry);
        const auto base   = store.Take().bytes;
        const int  shared = 0, other = 0;
        REQUIRE(store.Attach(kept(7, 100, 1, { { &shared, 5000 } })));
        REQUIRE(store.Attach(kept(8, 100, 1, { { &shared, 5000 } })));
        auto taken = store.Take();
        UNSCOPED_INFO("two companions that retain one payload count it once");
        REQUIRE((taken.companions == 2 && taken.companionBytes == 5200 && taken.bytes == base + 5200));
        UNSCOPED_INFO("a replacement of one that retains the same payload leaves it counted, and the other's bytes stand");
        REQUIRE(store.Attach(kept(7, 150, 1, { { &shared, 5000 } })));
        taken = store.Take();
        REQUIRE((taken.companions == 2 && taken.dropped == 1 && taken.companionBytes == 5250 && taken.bytes == base + 5250));
        UNSCOPED_INFO("the payload goes when the last companion that retains it goes, and not before");
        REQUIRE(store.Attach(kept(7, 150, 1, { { &other, 700 } })));
        taken = store.Take();
        REQUIRE((taken.companions == 2 && taken.companionBytes == 5000 + 100 + 700 + 150 && taken.bytes == base + taken.companionBytes));
        REQUIRE(store.Attach(kept(8, 100, 1)));
        taken = store.Take();
        REQUIRE((taken.companions == 2 && taken.companionBytes == 700 + 150 + 100 && taken.bytes == base + taken.companionBytes));
        store.DropCompanions();
        taken = store.Take();
        REQUIRE((taken.companions == 0 && taken.companionBytes == 0 && taken.bytes == base));
        LeaderGeometryStore bounded(8);
        bounded.SetCompanions(true);
        UNSCOPED_INFO("a companion's payloads are counted once for its admission, whatever the number of times it names one");
        REQUIRE(bounded.Attach(kept(7, 100, 1, { { &shared, 5000 }, { &shared, 5000 } })));
        taken = bounded.Take();
        REQUIRE((taken.companions == 1 && taken.companionBytes == 5100));
    }
    // A companion that cannot say what it retains is refused before the store changes.
    {
        struct Throwing final : LeaderCompanion
        {
            explicit Throwing(std::uint64_t key)
            : LeaderCompanion(key)
            {
            }

            void Retained(std::vector<LeaderRetained>&) const override
            {
                throw std::bad_alloc();
            }

            std::size_t Bytes() const noexcept override
            {
                return 100;
            }

            bool Replaces(const LeaderCompanion&) const noexcept override
            {
                return true;
            }
        };

        LeaderGeometryStore store;
        store.SetCompanions(true);
        REQUIRE(store.Attach(kept(7, 100, 1)));
        (void)store.Take();
        REQUIRE_THROWS_AS(store.Attach(std::make_shared<const Throwing>(7)), std::bad_alloc);
        const auto taken = store.Take();
        UNSCOPED_INFO("the companion kept stands, and no key or share was made for the one that was refused");
        REQUIRE((taken.companions == 1 && taken.dropped == 0 && taken.attached == 0 && taken.companionBytes == 100 && store.HasCompanion(7)));
        REQUIRE_THROWS_AS(store.Attach(std::make_shared<const Throwing>(8)), std::bad_alloc);
        REQUIRE((!store.HasCompanion(8) && !store.KeyState(8).seen && store.Take().companions == 1));
    }
    // A content search that is not a build's counts no lookup and no reuse, gives the bytes it hashed and compared,
    // and says why it found nothing.
    {
        LeaderGeometryStore store;
        std::uint64_t       hashed = 0, compared = 0;
        LeaderContentTrace  trace;
        store.Insert(a->query, a->geometry);
        (void)store.Take();
        UNSCOPED_INFO("a hit hashes the index bytes and the prefix, compares them, and counts a lookup of none");
        REQUIRE((store.FindContent(a->query, found, hashed, compared, &trace) && found.vertices == a->geometry.vertices));
        REQUIRE((hashed == a->index.size() + 16 && compared == a->index.size() + 16 && trace.equalIndex == 1));
        auto counts = store.Take();
        REQUIRE((counts.lookups == 0 && counts.reuses == 0));
        const auto unseen = storeInput(1, attributes, 9);
        REQUIRE(!store.FindContent(unseen->query, found, hashed, compared, &trace));
        UNSCOPED_INFO("the index bytes of an entry and a stream that differs in the prefix: the stage that failed is the stream digest");
        REQUIRE((trace.equalIndex == 1 && trace.streamDigest == 1 && trace.indexBytes == 0 && trace.streamBytes == 0 && trace.streamShort == 0 && trace.index == unseen->index.size() && trace.stream == 16 && trace.entryIndex == a->index.size() && trace.entryReach == 16));
        const auto other = storeInput(8, attributes, 1);
        REQUIRE(!store.FindContent(other->query, found, hashed, compared, &trace));
        UNSCOPED_INFO("other index bytes equal no entry's digest");
        REQUIRE((trace.equalIndex == 0 && trace.streamDigest == 0));
        auto shorter   = a->query;
        shorter.stream = shorter.stream.first(8);
        REQUIRE(!store.FindContent(shorter, found, hashed, compared, &trace));
        UNSCOPED_INFO("a stream shorter than the entry's prefix is a short stream, with both lengths");
        REQUIRE((trace.equalIndex == 1 && trace.streamShort == 1 && trace.stream == 8 && trace.entryReach == 16));
        counts = store.Take();
        REQUIRE((counts.lookups == 0 && counts.reuses == 0 && counts.mismatches == 0));
    }
    // Entries of one content under other descriptors share their copies; what a content search proved is not
    // compared again by the lookup of the store that follows it, unless the companions went off and on between, or
    // the store was cleared.
    {
        const std::array<NativeGameplayVertexAttribute, 1> other{ { { 95, 8, 0, 37, false, false } } };
        LeaderGeometryStore                                store;
        store.SetCompanions(true);
        auto first  = storeInput(5, attributes);
        auto second = storeInput(5, other);
        for (auto* input : { first.get(), second.get() })
        {
            input->query.indexBuffer  = std::make_shared<const std::vector<std::uint8_t>>(input->index);
            input->query.streamBuffer = std::make_shared<const std::vector<std::uint8_t>>(input->stream);
            input->query.indexBytes   = *input->query.indexBuffer;
            input->query.stream       = *input->query.streamBuffer;
            store.Insert(input->query, input->geometry);
        }
        (void)store.Take();
        std::uint64_t                 hashed = 0, compared = 0;
        NativeGameplayDecodedGeometry geometry;
        REQUIRE(store.FindContent(first->query, geometry, hashed, compared));
        UNSCOPED_INFO("the search compared the copies once");
        REQUIRE(compared == first->index.size() + 16);
        REQUIRE(store.Find(first->query, geometry));
        auto counts = store.Take();
        UNSCOPED_INFO("the lookup that follows compares none of what was proved");
        REQUIRE((counts.reuses == 1 && counts.bytesCompared == 0 && counts.bytesHashed == 0));
        UNSCOPED_INFO("a store whose companions went off and on in between proves nothing of the copies that stayed");
        REQUIRE(store.FindContent(first->query, geometry, hashed, compared));
        store.SetCompanions(false);
        store.SetCompanions(true);
        REQUIRE(store.Find(first->query, geometry));
        REQUIRE(store.Take().bytesCompared == first->index.size() + 16);
        UNSCOPED_INFO("a store that lost an entry in between proves nothing of the copies that stayed");
        REQUIRE(store.FindContent(first->query, geometry, hashed, compared));
        store.Enable(true);
        store.Insert(first->query, first->geometry);
        (void)store.Take();
        REQUIRE(store.Find(first->query, geometry));
        REQUIRE(store.Take().bytesCompared == first->index.size() + 16);
        UNSCOPED_INFO("a proof made of another store's search stands for none of this one's");
        LeaderGeometryStore later;
        later.SetCompanions(true);
        later.Insert(first->query, first->geometry);
        (void)later.Take();
        REQUIRE(later.Find(first->query, geometry));
        REQUIRE(later.Take().bytesCompared == first->index.size() + 16);
    }
    // The store of a run without companions is what it was before they existed: its entry counts the bytes it always
    // did, and its eviction order and counters are those of the least recently found entry going first, whether
    // companions were never on or were on and went off.
    {
        {
            LeaderGeometryStore one, two;
            one.Insert(a->query, a->geometry);
            two.Insert(b->query, b->geometry);
            const auto taken = one.Take(), second = two.Take();
            const auto parts = sizeof(NativeGameplayVertexAttribute) + a->index.size() + 16 + a->geometry.vertices->size() + a->geometry.indices->Values().size_bytes();
            UNSCOPED_INFO("an entry counts its object, attributes, index copy, stream prefix and payloads: the object is the same for every entry, and not what the build's container checks make it");
            REQUIRE((taken.bytes > parts && taken.bytes == second.bytes && taken.bytes - parts < 1024));
        }
        const auto run = [&](bool wasOn)
        {
            LeaderGeometryStore store(3);
            if (wasOn)
            {
                store.SetCompanions(true);
                store.SetCompanions(false);
            }
            NativeGameplayDecodedGeometry found;
            const auto                    d = storeInput(4, attributes);
            store.Insert(a->query, a->geometry);
            store.Insert(b->query, b->geometry);
            store.Insert(c->query, c->geometry);
            REQUIRE(store.Find(a->query, found));
            store.Insert(d->query, d->geometry);
            UNSCOPED_INFO("the entry found least recently went");
            REQUIRE((!store.Find(b->query, found) && store.Find(a->query, found) && store.Find(c->query, found) && store.Find(d->query, found)));
            return store.Take();
        };
        const auto never = run(false), off = run(true);
        REQUIRE((never.lookups == off.lookups && never.reuses == off.reuses && never.mismatches == off.mismatches && never.bytesHashed == off.bytesHashed && never.bytesCompared == off.bytesCompared && never.inserts == off.inserts && never.evictions == off.evictions && never.returned == off.returned && never.entries == off.entries && never.bytes == off.bytes));
        REQUIRE((never.inserts == 4 && never.evictions == 1 && never.returned == 1 && never.entries == 3 && never.companions == 0 && off.companions == 0 && off.attached == 0 && off.dropped == 0));
    }
}

// The decode of a normalized byte rounds as the calling thread's mode says, so equal bytes under two modes
// never share a store entry, and each build equals a fresh decode under its mode.
void contentReuseRounding()
{
    struct Mode
    {
        explicit Mode(int mode) noexcept
        : saved(std::fegetround())
        {
            std::fesetround(mode);
        }

        ~Mode()
        {
            std::fesetround(saved);
        }

        Mode(const Mode&)            = delete;
        Mode& operator=(const Mode&) = delete;

        int saved;
    };

    const auto form  = bodyForm();
    const auto parts = partsFor(form);
    // The guest's viewport words in the shadow are computed under the mode that draws, as a build checks them.
    const auto memoryUnder = [&](int mode)
    {
        const Mode scope(mode);
        auto       memory = memoryFor(form);
        // Every vertex carries distinct bytes in the two normalized byte attributes.
        auto&         vertices = memory.At(kVertices, true);
        std::uint32_t next     = 3;
        for (std::uint32_t v = 0; v < kLeaderVertexCount; ++v)
            for (const std::uint32_t offset : { 44U, 48U })
                for (std::uint32_t lane = 0; lane < 4; ++lane)
                    vertices[v * form.stride + offset + lane] = static_cast<std::uint8_t>(next++ * 7);
        return memory;
    };
    auto memoryNearest = memoryUnder(FE_TONEAREST), memoryDownward = memoryUnder(FE_DOWNWARD);
    SetLeaderContentReuse(false);
    DirectBuild nearest, downward;
    {
        const Mode mode(FE_TONEAREST);
        nearest = buildLeaderDirect(form, parts, memoryNearest);
    }
    {
        const Mode mode(FE_DOWNWARD);
        downward = buildLeaderDirect(form, parts, memoryDownward);
    }
    REQUIRE((nearest.built && downward.built));
    UNSCOPED_INFO("the two modes decode these bytes differently");
    REQUIRE(NativeRecipeDifference(nearest.recipe, downward.recipe) != nullptr);

    SetLeaderContentReuse(true);
    TakeLeaderBuildCounts();
    const auto build = [&](int mode, const DirectBuild& fresh, std::uint64_t reuses)
    {
        const Mode scope(mode);
        const auto built  = buildLeaderDirect(form, parts, mode == FE_TONEAREST ? memoryNearest : memoryDownward);
        const auto counts = TakeLeaderBuildCounts().geometry;
        UNSCOPED_INFO("the build is a fresh decode under its own mode");
        REQUIRE((built.built && NativeRecipeDifference(built.recipe, fresh.recipe) == nullptr));
        UNSCOPED_INFO("only a build under the mode of an earlier one reuses");
        REQUIRE((counts.lookups == 1 && counts.reuses == reuses));
        return built;
    };
    build(FE_TONEAREST, nearest, 0);
    const auto firstUpward = build(FE_DOWNWARD, downward, 0);
    const auto again       = build(FE_DOWNWARD, downward, 1);
    const auto back        = build(FE_TONEAREST, nearest, 1);
    UNSCOPED_INFO("a reuse shares the payloads of its own mode alone");
    REQUIRE((again.recipe.sharedVertexData && back.recipe.sharedVertexData && again.recipe.sharedVertexData != back.recipe.sharedVertexData && !firstUpward.recipe.sharedVertexData));
    SetLeaderContentReuse(false);
}

// The leader family builds a draw and the scene family files it; a draw of buffers the guest recreated with the
// bytes it read is served by a twin of that entry, and a guest write, a table change and an allocation failure
// while the twin is made each leave the draw to the families' build.
void rebindThroughLeader()
{
    const auto form = bodyForm();
    const auto root = writePack(form);
    corpus_fixture::writeText(root / "scene" / "family.toml", "schema_version = 1\nfamily = \"scene\"\ncontract = \"scene.corpus.v1\"\nstages = [\"vs-main\", \"ps-main\"]\n");
    corpus_fixture::writeText(root / "pack.toml", corpus_fixture::packToml("[\"vs-main\", \"ps-main\"]", "[\"leader\", \"scene\"]"));
    Parts parts;
    parts.pack   = loadPack(root);
    parts.family = *parts.pack->FindFamily(form.family);

    struct Wiring
    {
        GuestResourceMirrors mirrors{ { .watch = [](std::uint32_t, std::uint32_t)
                                        {
                                            return true;
                                        } } };
        std::map<std::tuple<GuestResourceKind, std::uint32_t, std::uint32_t, std::uint32_t>, std::uint32_t> headers;
        std::uint32_t                                                                                       nextHeader = 1;
    };

    auto wiring = std::make_shared<Wiring>();
    auto memory = memoryFor(form);
    padStream(memory, 64);
    auto read = readerFor(memory);
    read.view = [&memory](std::uint64_t address, std::uint64_t size, bool physical) -> std::span<const std::uint8_t>
    {
        for (const auto& region : memory.regions)
            if (region.physical == physical && address >= region.address && address - region.address + size <= region.bytes.size())
                return std::span<const std::uint8_t>(region.bytes).subspan(address - region.address, size);
        return {};
    };
    read.shaderCache      = std::make_shared<GuestShaderReadCache>();
    const auto base       = static_cast<GuestMemoryRead>(read);
    read.mirroredResource = [wiring, base](const GuestResourceRead& request) -> std::optional<GuestBytes>
    {
        if (base(request.address, request.size, true).size() != request.size)
            return std::nullopt;
        const auto range = [&](std::uint32_t address, std::uint32_t size)
        {
            return base(address, size, true);
        };
        auto bound = wiring->mirrors.Bind(request, range);
        if (!bound)
        {
            GuestResourceRegistration registration;
            registration.kind = request.kind;
            if (request.kind == GuestResourceKind::IndexBuffer && request.header)
                registration.header = request.header;
            else
            {
                auto& header = wiring->headers[{ request.kind, request.address, request.size, request.words[1] }];
                if (!header)
                    header = wiring->nextHeader++;
                registration.header = header;
            }
            registration.words     = request.words;
            registration.ranges[0] = { request.address, request.size };
            wiring->mirrors.Register(registration);
            bound = wiring->mirrors.Bind(request, range);
        }
        return bound;
    };

    auto              leaderFamily = familyFor(form, parts.pack, read);
    auto              scene        = MakeSceneCorpusDrawFamily(read, parts.pack);
    const auto* const table        = scene.target<SceneCorpusFamily>();
    REQUIRE(table != nullptr);
    table->Vouch(1);
    const auto composed   = ComposeNativeDrawFamilies({ leaderFamily, scene });
    const auto submission = submissionFor(form);
    const auto counters   = [&]
    {
        return table->Counters().leader;
    };
    const auto serve = [&]
    {
        Outcome served;
        served.result = composed(submission, served.recipe, served.detail) ? NativeDrawFamilyResult::Built : NativeDrawFamilyResult::NotMine;
        return served;
    };
    // The recipe a fresh build gives for the draw with its buffers `target` bytes on, after `edit`.
    const auto fresh = [&](std::uint32_t target, const std::function<void(FakeMemory&)>& edit)
    {
        auto memoryOf = memoryFor(form);
        padStream(memoryOf, 64);
        if (target)
            relocateBuffers(memoryOf, target);
        edit(memoryOf);
        const LeaderContentPause alone;
        const auto               built = buildLeaderDirect(form, parts, memoryOf);
        REQUIRE(built.built);
        return built.recipe;
    };
    std::uint32_t at    = 0;
    const auto    place = [&](std::uint32_t target)
    {
        for (auto& region : memory.regions)
            if (region.physical && (region.address == kVertices + at || region.address == kIndices + at))
                region.address = region.address - at + target;
        put(memory.At(kG, false), 0x778, (kVertices + target) | 3);
        put(memory.At(kIndexBuffer, false), 24, kIndices + target);
        at = target;
    };
    const auto none = [](FakeMemory&)
    {
    };
    const auto sameAs = [&](const Outcome& served, const NativeDrawReplayRecipe& expected)
    {
        const auto* difference = served.result == NativeDrawFamilyResult::Built ? NativeRecipeDifference(served.recipe, expected) : "not built";
        UNSCOPED_INFO(std::string("the draw differs from the fresh build in: ") + (difference ? difference : "nothing") + " " + served.detail);
        return served.result == NativeDrawFamilyResult::Built && NativeRecipeDifference(served.recipe, expected) == nullptr;
    };

    SetSceneCorpusDrawMemo(true, 0, false, true, 0, true);
    SetSceneCorpusLeaderFast(false);
    SetSceneCorpusLeaderFast(true);
    SetLeaderContentReuse(true);
    SetSceneCorpusLeaderRebind(true);
    table->Counters(true);
    UNSCOPED_INFO("the first draw is built by the leader family and filed by the scene family: " + std::to_string(counters().notFiled) + " not filed");
    {
        const auto first = serve();
        REQUIRE(first.result == NativeDrawFamilyResult::Built);
        REQUIRE((counters().filed == 1 && counters().entries == 1));
        UNSCOPED_INFO("a repeat is a hit");
        REQUIRE((serve().result == NativeDrawFamilyResult::Built && counters().hits == 1));
    }
    // Buffers recreated at new addresses with the bytes they had.
    {
        place(0x10000);
        const auto before = counters();
        const auto served = serve();
        UNSCOPED_INFO("the draw of the recreated buffers is the leader family's build, served by a rebound entry");
        REQUIRE(sameAs(served, fresh(0x10000, none)));
        REQUIRE((counters().rebound == before.rebound + 1 && counters().hits == before.hits + 1 && counters().filed == before.filed && counters().rebindHashed > before.rebindHashed));
    }
    // A word changes while the buffers are bound: a constant, which a hit patches from the draw's words as they
    // stand, is served as the changed draw either way; a state word the build read is a race, and the twin is
    // not made of two states.
    {
        const auto constant = [](FakeMemory& changed)
        {
            changed.At(kG, false)[0x1784 + 3] ^= 0x01;
        };
        const auto blend = [](FakeMemory& changed)
        {
            put(changed.At(kG, false), 0x2938, kLeaderBlendControls[1]);
        };
        const auto unblend = [](FakeMemory& changed)
        {
            put(changed.At(kG, false), 0x2938, kLeaderBlendControls[0]);
        };
        std::uint32_t target = 0x20000;
        using Edit           = std::function<void(FakeMemory&)>;
        for (const auto& [what, change, undo, raced] : { std::tuple<const char*, Edit, Edit, bool>{ "a constant", constant, constant, false }, { "a blend control", blend, unblend, true } })
        {
            place(target);
            const auto expected = fresh(target, change);
            const auto before   = counters();
            {
                rerevved::tests::RebindProbe probe([&](int phase)
                                                   {
                                                       if (phase == 0)
                                                           change(memory);
                                                   });
                const auto                   served = serve();
                UNSCOPED_INFO(std::string(what) + " written while the buffers are bound is the changed draw");
                REQUIRE(sameAs(served, expected));
            }
            UNSCOPED_INFO(std::string(what) + " written while the buffers are bound: the attempt is " + (raced ? "a race" : "served or a race"));
            REQUIRE((raced ? counters().rebindRaced == before.rebindRaced + 1 && counters().rebound == before.rebound : counters().rebindRaced + counters().rebound == before.rebindRaced + before.rebound + 1));
            REQUIRE(counters().rebindHashed > before.rebindHashed);
            undo(memory);
            target += 0x1000;
        }
    }
    // A stream written after it was bound is the changed draw.
    {
        place(0x30000);
        const auto flip = [](FakeMemory& changed, std::uint32_t target)
        {
            changed.At(kVertices + target, true)[3] ^= 0x10;
        };
        const auto expected = fresh(0x30000, [&](FakeMemory& changed)
                                    {
                                        flip(changed, 0x30000);
                                    });
        const auto before   = counters();
        {
            rerevved::tests::RebindProbe probe([&](int phase)
                                               {
                                                   if (phase != 1)
                                                       return;
                                                   flip(memory, 0x30000);
                                                   const auto& region = memory.At(kVertices + 0x30000, true);
                                                   wiring->mirrors.Written(kVertices + 0x30000, kVertices + 0x30000 + std::uint32_t(region.size()));
                                               });
            const auto                   served = serve();
            UNSCOPED_INFO("a stream written while the lookup binds it is the changed draw");
            REQUIRE(sameAs(served, expected));
        }
        UNSCOPED_INFO("the twin was filed with the stamp of the bytes it holds, which rejects it");
        REQUIRE((counters().rebindFiled == before.rebindFiled + 1 && counters().stamp == before.stamp + 1 && counters().rebound == before.rebound));
        flip(memory, 0x30000);
    }
    // The bytes of recreated buffers are hashed once: by the companion lookup, and the families' own lookup of the
    // content store, which follows when it finds none, reads the digests from the memo.
    {
        place(0x38000);
        memory.At(kVertices + 0x38000, true)[3] ^= 0x20;
        const auto before = counters();
        (void)LeaderContentStore().Take();
        const auto served = serve();
        const auto taken  = LeaderContentStore().Take();
        UNSCOPED_INFO("a stream the store holds no entry of is the changed draw");
        REQUIRE(sameAs(served, fresh(0x38000, [](FakeMemory& changed)
                                     {
                                         changed.At(kVertices + 0x38000, true)[3] ^= 0x20;
                                     })));
        UNSCOPED_INFO("each recreated buffer was hashed once, in the companion lookup, and the store's own lookup and insert hashed none");
        REQUIRE((counters().rebindContent == before.rebindContent + 1 && counters().rebound == before.rebound && counters().rebindHashed > before.rebindHashed));
        REQUIRE((taken.lookups >= 1 && taken.bytesHashed == 0));
        UNSCOPED_INFO("and the search says why: the stream prefix is new, the index is not");
        REQUIRE(counters().rebindFaults[std::size_t(RebindFault::ContentNewStream)] == before.rebindFaults[std::size_t(RebindFault::ContentNewStream)] + 1);
        memory.At(kVertices + 0x38000, true)[3] ^= 0x20;
    }
    // A word the key reads is written while the buffers are bound, of a draw whose bytes no companion holds: the
    // attempt is a race, not a draw of content nobody kept.
    {
        const auto blend = [](FakeMemory& changed)
        {
            put(changed.At(kG, false), 0x2938, kLeaderBlendControls[1]);
        };
        const auto unblend = [](FakeMemory& changed)
        {
            put(changed.At(kG, false), 0x2938, kLeaderBlendControls[0]);
        };
        const auto changeStream = [](FakeMemory& changed)
        {
            changed.At(kVertices + 0x3C000, true)[3] ^= 0x40;
        };
        place(0x3C000);
        changeStream(memory);
        const auto expected = fresh(0x3C000, [&](FakeMemory& changed)
                                    {
                                        changeStream(changed);
                                        blend(changed);
                                    });
        const auto before   = counters();
        Outcome    served;
        {
            rerevved::tests::RebindProbe probe([&](int phase)
                                               {
                                                   if (phase == 1)
                                                       blend(memory);
                                               });
            served = serve();
        }
        UNSCOPED_INFO("the draw is the changed draw");
        REQUIRE(sameAs(served, expected));
        UNSCOPED_INFO("a word written meanwhile is a race, whatever the store held");
        REQUIRE((counters().rebindRaced == before.rebindRaced + 1 && counters().rebindContent == before.rebindContent && counters().rebound == before.rebound));
        unblend(memory);
        changeStream(memory);
    }
    // Content the store holds that no companion was made of, with another index maximum than the companion's build: a
    // stream reaching one vertex further and a payload of one more vertex. The companion's recipe takes the found
    // geometry, so the draw equals a build that never saw the companion.
    {
        constexpr std::uint32_t kTarget = 0xA0000;
        const auto              longer  = [](FakeMemory& changed)
        {
            changed.At(kIndices + kTarget, true)[23] = 8;
        };
        {
            // A build outside the scene family keeps its geometry and no companion.
            auto other = memoryFor(form);
            padStream(other, 64);
            relocateBuffers(other, kTarget);
            longer(other);
            REQUIRE(buildLeaderDirect(form, parts, other).built);
        }
        const auto expected = fresh(kTarget, longer);
        REQUIRE(NativeRecipeDifference(expected, fresh(kTarget, none)) != nullptr);
        place(kTarget);
        longer(memory);
        const auto before = counters();
        const auto served = serve();
        UNSCOPED_INFO("a draw of content with a longer index reach is served by a companion of shorter reach, with the found geometry");
        REQUIRE(sameAs(served, expected));
        REQUIRE((counters().rebound == before.rebound + 1 && counters().hits == before.hits + 1));
        memory.At(kIndices + kTarget, true)[23] = 7;
    }
    // The table is emptied on another thread while the buffers are bound.
    {
        place(0x40000);
        const auto expected = fresh(0x40000, none);
        const auto before   = counters();
        Outcome    other;
        {
            rerevved::tests::RebindProbe probe([&](int phase)
                                               {
                                                   if (phase != 0)
                                                       return;
                                                   SetSceneCorpusLeaderFast(false);
                                                   std::thread([&]
                                                               {
                                                                   other = serve();
                                                               })
                                                       .join();
                                               });
            const auto                   served = serve();
            UNSCOPED_INFO("a draw whose table was emptied while it was bound is built by the families");
            REQUIRE(sameAs(served, expected));
        }
        REQUIRE(sameAs(other, expected));
        REQUIRE((counters().rebindRaced == before.rebindRaced + 1 && counters().rebound == before.rebound && counters().rebindFiled == before.rebindFiled));
        SetSceneCorpusLeaderFast(true);
    }
    // The guest changes the index object's header and a state word an older entry of the draw's own buffers read,
    // while the buffers are bound. The older entry equals the draw's key but for the header and its words equal
    // the guest's now: a lookup that searched for the key it made before the unlock would serve its geometry for a
    // header the guest has changed. The attempt is a race and the draw is the families' build.
    {
        const auto blend = [](FakeMemory& changed)
        {
            put(changed.At(kG, false), 0x2938, kLeaderBlendControls[1]);
        };
        const auto unblend = [](FakeMemory& changed)
        {
            put(changed.At(kG, false), 0x2938, kLeaderBlendControls[0]);
        };
        const auto endian = [](FakeMemory& changed)
        {
            changed.At(kIndexBuffer, false)[0] ^= 0x20;
        };
        place(0x60000);
        REQUIRE(serve().result == NativeDrawFamilyResult::Built);
        place(0x70000);
        blend(memory);
        REQUIRE(serve().result == NativeDrawFamilyResult::Built);
        place(0x60000);
        const auto before = counters();
        {
            rerevved::tests::RebindProbe probe([&](int phase)
                                               {
                                                   if (phase != 0)
                                                       return;
                                                   unblend(memory);
                                                   endian(memory);
                                               });
            // The families may refuse the draw of the changed header; the older entry must not serve it either way.
            (void)serve();
        }
        UNSCOPED_INFO("it is a race, and the older entry did not serve it");
        REQUIRE((counters().rebindRaced == before.rebindRaced + 1 && counters().hits == before.hits && counters().rebound == before.rebound));
        UNSCOPED_INFO("the older entry was not even matched: the lookup is a miss without a stamp check");
        REQUIRE((counters().stamp == before.stamp && counters().otherMisses == before.otherMisses && counters().keyBytes + counters().noEntry == before.keyBytes + before.noEntry + 1));
        endian(memory);
    }
    // A state word the key reads is written after the buffers were bound and the guest's words were taken again
    // and copied: while the twin is made (phase 2) or as it is filed (phase 3). No check inside the attempt can
    // see it. The draw is the changed draw, built by the families: a twin that does not match the words the
    // guest holds when it is served is a miss.
    {
        const auto blend = [](FakeMemory& changed)
        {
            put(changed.At(kG, false), 0x2938, kLeaderBlendControls[1]);
        };
        const auto unblend = [](FakeMemory& changed)
        {
            put(changed.At(kG, false), 0x2938, kLeaderBlendControls[0]);
        };
        std::uint32_t target = 0x90000;
        for (const int written : { 2, 3 })
        {
            place(target);
            const auto expected = fresh(target, blend);
            const auto before   = counters();
            {
                rerevved::tests::RebindProbe probe([&](int phase)
                                                   {
                                                       if (phase == written)
                                                           blend(memory);
                                                   });
                const auto                   served = serve();
                UNSCOPED_INFO("a word written at phase " + std::to_string(written) + " is the changed draw");
                REQUIRE(sameAs(served, expected));
            }
            UNSCOPED_INFO("a twin that no longer matches the guest's words is not served, at phase " + std::to_string(written));
            REQUIRE((counters().rebound == before.rebound && counters().hits == before.hits));
            UNSCOPED_INFO("the twin is filed, and no draw matches it");
            REQUIRE((counters().rebindFiled == before.rebindFiled + 1 && counters().rebindRaced == before.rebindRaced));
            unblend(memory);
            target += 0x1000;
        }
    }
    // An allocation failure while the twin is filed is no draw's failure.
    {
        place(0);
        REQUIRE(serve().result == NativeDrawFamilyResult::Built);
        place(0x50000);
        const auto expected = fresh(0x50000, none);
        const auto before   = counters();
        {
            rerevved::tests::RebindProbe probe([&](int phase)
                                               {
                                                   if (phase == 3)
                                                       throw std::bad_alloc();
                                               });
            const auto                   served = serve();
            UNSCOPED_INFO("an allocation failure while the twin is filed is built by the families");
            REQUIRE(sameAs(served, expected));
        }
        REQUIRE((counters().rebindFailed == before.rebindFailed + 1 && counters().rebound == before.rebound && counters().rebindFiled == before.rebindFiled));
        UNSCOPED_INFO("the entry the families filed serves the next draw");
        REQUIRE((sameAs(serve(), expected) && counters().hits == before.hits + 1));
    }
    // The stretch pattern through the leader family: 20 models each in 9 poses, more contents than the table holds,
    // every draw in buffers the guest recreated, for several cycles. With the option off the store is the store of
    // a run without companions: it holds each content once, reuses it from the second cycle and keeps nothing else.
    // With it on, the first cycle is built and every later draw is served by an entry made from the store's
    // companion, with no family build, store lookup or filing of a build, and equals the first cycle's draw.
    {
        constexpr std::uint32_t kModels = 20, kPoses = 9, kCycles = 3, kContents = kModels * kPoses;
        static_assert(kContents > 64);
        auto       original = memoryFor(form);
        const auto base3    = original.At(kVertices, true)[3];
        const auto base4    = original.At(kVertices, true)[4];
        const auto poseOf   = [&](std::uint32_t m, std::uint32_t p)
        {
            return [=](FakeMemory& changed, std::uint32_t target)
            {
                auto& stream = changed.At(kVertices + target, true);
                stream[3]    = static_cast<std::uint8_t>(base3 ^ (m + 1));
                stream[4]    = static_cast<std::uint8_t>(base4 ^ (p + 1));
            };
        };
        std::uint32_t next = 0;
        const auto    draw = [&](std::uint32_t m, std::uint32_t p, std::uint32_t& target)
        {
            target = 0x100000 + 0x1000 * next++;
            place(target);
            poseOf(m, p)(memory, target);
            return serve();
        };
        // The fresh builds of every eleventh content, made before the store is looked at.
        std::map<std::uint32_t, NativeDrawReplayRecipe> references;
        SetLeaderContentReuse(false);
        for (std::uint32_t p = 0; p < kPoses; ++p)
            for (std::uint32_t m = 0; m < kModels; ++m)
                if ((m * kPoses + p) % 11 == 0)
                {
                    const auto target = 0x100000 + 0x1000 * (p * kModels + m);
                    references.emplace(m * kPoses + p, fresh(target, [&](FakeMemory& changed)
                                                             {
                                                                 poseOf(m, p)(changed, target);
                                                             }));
                }
        const auto cycle = [&](std::vector<Outcome>& drawn, std::uint32_t number)
        {
            drawn.resize(kContents);
            for (std::uint32_t p = 0; p < kPoses; ++p)
                for (std::uint32_t m = 0; m < kModels; ++m)
                {
                    std::uint32_t target = 0;
                    auto          served = draw(m, p, target);
                    UNSCOPED_INFO(std::format("model {} in pose {} of cycle {}", m, p, number));
                    REQUIRE(served.result == NativeDrawFamilyResult::Built);
                    if (const auto reference = references.find(m * kPoses + p); reference != references.end() && !number)
                        REQUIRE(sameAs(served, reference->second));
                    if (number)
                        REQUIRE(sameAs(served, drawn[m * kPoses + p].recipe));
                    else
                        drawn[m * kPoses + p] = std::move(served);
                }
        };
        std::vector<Outcome> first;
        // The option off.
        {
            SetSceneCorpusLeaderRebind(false);
            SetLeaderContentReuse(false);
            SetLeaderContentReuse(true);
            const auto kept = counters();
            cycle(first, 0);
            auto stats = LeaderContentStore().Take();
            UNSCOPED_INFO("the first cycle builds each content once, and the store keeps it and nothing else");
            REQUIRE((stats.lookups == kContents && stats.reuses == 0 && stats.inserts == kContents && stats.evictions == 0 && stats.returned == 0 && stats.entries == kContents && stats.attached == 0 && stats.dropped == 0 && stats.companions == 0 && stats.companionBytes == 0));
            const auto           bytes = stats.bytes;
            std::vector<Outcome> again;
            again = first;
            cycle(again, 1);
            stats = LeaderContentStore().Take();
            UNSCOPED_INFO("the second cycle reuses every content and files, compares and evicts nothing else");
            REQUIRE((stats.lookups == kContents && stats.reuses == kContents && stats.inserts == 0 && stats.evictions == 0 && stats.returned == 0 && stats.mismatches == 0 && stats.bytes == bytes && stats.entries == kContents && stats.companions == 0 && stats.attached == 0));
            UNSCOPED_INFO("with the option off nothing is kept, attempted or rebound");
            REQUIRE((counters().rebound == kept.rebound && counters().rebindKept == kept.rebindKept && counters().rebindAttempts == kept.rebindAttempts && counters().rebindNoCandidate == kept.rebindNoCandidate));
        }
        // The option on.
        {
            SetSceneCorpusLeaderRebind(true);
            SetLeaderContentReuse(false);
            SetLeaderContentReuse(true);
            next = 0;
            std::vector<Outcome> drawn;
            for (std::uint32_t number = 0; number < kCycles; ++number)
            {
                const auto before = counters();
                (void)LeaderContentStore().Take();
                cycle(drawn, number);
                const auto after = counters();
                const auto stats = LeaderContentStore().Take();
                if (!number)
                {
                    UNSCOPED_INFO("the first cycle is built: every content is new to the store, and each build keeps a companion");
                    REQUIRE((after.rebound == before.rebound && stats.lookups == kContents && stats.inserts == kContents && stats.reuses == 0 && stats.attached == kContents && after.rebindKept - before.rebindKept == kContents));
                }
                else
                {
                    UNSCOPED_INFO(std::format("cycle {}: every draw is served by an entry made from a companion; nothing is built, filed or looked up in the store", number));
                    REQUIRE((after.rebound - before.rebound == kContents && after.hits - before.hits == kContents && after.filed == before.filed && after.noEntry == before.noEntry && stats.lookups == 0 && stats.inserts == 0 && stats.attached == 0 && stats.evictions == 0));
                    REQUIRE((after.rebindContent == before.rebindContent && after.rebindWords == before.rebindWords && after.rebindRaced == before.rebindRaced && after.rebindFailed == before.rebindFailed));
                    UNSCOPED_INFO("each attempt hashed and compared the draw's bytes once");
                    REQUIRE((after.rebindAttempts - before.rebindAttempts == kContents && after.rebindHashed > before.rebindHashed && after.rebindCompared > before.rebindCompared));
                }
                UNSCOPED_INFO("every draw of the site is in one state, so one companion stands for all the contents the store holds");
                REQUIRE((after.entries <= 64 && stats.entries >= kContents && stats.companions == 1));
            }
        }
    }
    // The same contents drawn by several draw sites, each its own shader object of one code at another address, so
    // each its own companion key: more sites than the companions one key may keep, and a content kept once in the
    // store for all of them. A draw is rebound by the companion of its own site, whatever the number of sites that
    // share its content: after the first cycle no draw is built, filed by a build or looked up in the store.
    {
        constexpr std::uint32_t kSites = 6, kPoses = 12, kCycles = 3;
        static_assert(kSites > kCompanionsPerKey);
        // Past the addresses of the draws above, whose buffers the mirror registry may still hold.
        constexpr std::uint32_t           kBase = 0x400000;
        std::array<std::uint32_t, kSites> objects{};
        for (std::uint32_t site = 0; site < kSites; ++site)
        {
            const std::uint32_t             delta = 0x2000 * site;
            std::vector<FakeMemory::Region> copies;
            for (const auto& region : memory.regions)
                if (!region.physical && region.address >= kVs && region.address < kVs + 0x1000)
                    copies.push_back({ region.address + delta, false, region.bytes });
            if (site)
                for (auto& copy : copies)
                    memory.Add(copy.address, false, std::move(copy.bytes));
            objects[site] = kVs + delta;
        }
        auto       original = memoryFor(form);
        const auto base3    = original.At(kVertices, true)[3];
        const auto base4    = original.At(kVertices, true)[4];
        const auto poseOf   = [&](std::uint32_t p)
        {
            return [=](FakeMemory& changed, std::uint32_t target)
            {
                auto& stream = changed.At(kVertices + target, true);
                stream[3]    = static_cast<std::uint8_t>(base3 ^ (p + 1));
                stream[4]    = static_cast<std::uint8_t>(base4 ^ (p + 1));
            };
        };
        // The fresh builds of every fifth content, made before the store is looked at.
        std::map<std::uint32_t, NativeDrawReplayRecipe> references;
        SetLeaderContentReuse(false);
        for (std::uint32_t p = 0; p < kPoses; p += 5)
            references.emplace(p, fresh(kBase, [&](FakeMemory& changed)
                                        {
                                            poseOf(p)(changed, kBase);
                                        }));
        SetSceneCorpusLeaderRebind(true);
        SetLeaderContentReuse(true);
        std::uint32_t        next = 0;
        std::vector<Outcome> drawn(kSites * kPoses);
        for (std::uint32_t cycle = 0; cycle < kCycles; ++cycle)
        {
            const auto before = counters();
            (void)LeaderContentStore().Take();
            for (std::uint32_t p = 0; p < kPoses; ++p)
                for (std::uint32_t s = 0; s < kSites; ++s)
                {
                    const std::uint32_t target = kBase + 0x1000 * next++;
                    place(target);
                    poseOf(p)(memory, target);
                    put(memory.At(kG, false), 0x3198, objects[s]);
                    auto served = serve();
                    UNSCOPED_INFO(std::format("site {} in pose {} of cycle {}", s, p, cycle));
                    REQUIRE(served.result == NativeDrawFamilyResult::Built);
                    if (const auto reference = references.find(p); reference != references.end() && !cycle)
                    {
                        UNSCOPED_INFO(std::format("site {} in pose {} of cycle {}", s, p, cycle));
                        REQUIRE(sameAs(served, reference->second));
                    }
                    if (cycle)
                        REQUIRE(sameAs(served, drawn[s * kPoses + p].recipe));
                    else
                        drawn[s * kPoses + p] = std::move(served);
                }
            const auto after = counters();
            const auto stats = LeaderContentStore().Take();
            if (!cycle)
            {
                UNSCOPED_INFO("the first cycle: the first pose is built at every site, the first site builds and stores each later pose, and the other sites rebind it from their companions");
                REQUIRE((after.rebound - before.rebound == (kSites - 1) * (kPoses - 1) && stats.inserts == kPoses && stats.reuses == kSites - 1 && stats.attached == kSites + kPoses - 1));
                UNSCOPED_INFO("a site's later builds replace its companion, so each of the sites keeps one; the first draw of each site found none, and the first site's later poses were new to the store");
                REQUIRE((stats.companions == kSites && after.rebindFaults[std::size_t(RebindFault::NoneNever)] - before.rebindFaults[std::size_t(RebindFault::NoneNever)] == kSites && after.rebindFaults[std::size_t(RebindFault::ContentNewStream)] - before.rebindFaults[std::size_t(RebindFault::ContentNewStream)] == kPoses - 1));
                UNSCOPED_INFO("every site after the first found the companions of the others, which differ from it in the vertex shader object alone");
                REQUIRE((after.rebindNearestLookups - before.rebindNearestLookups == kSites - 1 && after.rebindNearest[std::size_t(RebindKeyField::VertexObject)] - before.rebindNearest[std::size_t(RebindKeyField::VertexObject)] == kSites - 1 && after.rebindNearest[std::size_t(RebindKeyField::Caller)] == before.rebindNearest[std::size_t(RebindKeyField::Caller)] && after.rebindNearest[std::size_t(RebindKeyField::Cache)] == before.rebindNearest[std::size_t(RebindKeyField::Cache)]));
            }
            else
            {
                UNSCOPED_INFO(std::format("cycle {}: every draw is served by the companion of its site and the content the store holds once for all the sites", cycle));
                REQUIRE((after.rebound - before.rebound == kSites * kPoses && after.hits - before.hits == kSites * kPoses && after.filed == before.filed && stats.lookups == 0 && stats.inserts == 0 && stats.attached == 0 && stats.dropped == 0));
                REQUIRE((after.rebindContent == before.rebindContent && after.rebindWords == before.rebindWords && after.rebindNoCandidate == before.rebindNoCandidate && after.rebindRaced == before.rebindRaced && after.rebindFailed == before.rebindFailed));
                REQUIRE((stats.companions == kSites && stats.entries == kPoses));
            }
        }
        put(memory.At(kG, false), 0x3198, kVs);
    }
    SetSceneCorpusLeaderRebind(false);
    SetLeaderContentReuse(false);
    SetSceneCorpusLeaderFast(false);
    SetSceneCorpusDrawMemo(true, 0);
}

} // namespace

TEST_CASE("corpus_leader_movie_leader", "[ctest][corpus-leader-movie][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  for (const auto& form : { bodyForm(), secondForm(), bandForm(), formatsForm() })
                  {
                      builds(form);
                      buildsWithInputs(form);
                  }
                  const auto form = bodyForm();
                  staleIdentity(form);
                  leaderErrorOrder(form);
                  leaderErrorOrder(bandForm());
                  exactOffsets(form);
                  unlistedPair(form);
                  unlistedPair(bandForm());
                  staleLinkage(form);
                  literalShape();
                  buildProfile();
                  contentReuse();
                  geometryStoreBounds();
                  contentReuseRounding();
                  rebindThroughLeader();
              });
}

TEST_CASE("corpus_leader_movie_movie", "[ctest][corpus-leader-movie][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  const auto form = movieForm();
                  builds(form);
                  buildsWithInputs(form);
                  staleIdentity(form);
                  movieErrorOrder(form);
                  exactOffsets(form);
                  unlistedPair(form);
                  staleLinkage(form);
              });
}

TEST_CASE("corpus_leader_movie_band_routing", "[ctest][corpus-leader-movie][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks(bandRouting);
}

TEST_CASE("corpus_leader_movie_outputs_and_guards", "[ctest][corpus-leader-movie][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  outputs();
                  biasGuard();
                  oneDimensionalSlot();
                  memoryExport();
                  foreign();
              });
}

TEST_CASE("corpus_leader_movie_admission", "[ctest][corpus-leader-movie][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks(admission);
}

TEST_CASE("corpus_leader_movie_reads", "[ctest][corpus-leader-movie][timeout-300]")
{
    rerevved::tests::ScopedLogging logging;
    withPacks([]
              {
                  reads();
                  shortReads();
                  claimGate();
              });
}
