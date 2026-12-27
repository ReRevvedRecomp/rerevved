// Executes translated vertex fetch and export controls on D3D12 against the guest
// patch model. The vertex stage is synthetic (native_corpus_controls_gen.py): four
// fetch sites, a position export, a predicate setter export, two linkage-listed
// exports and a linkage-listed export of the vertex index scaled by c0.w. Each case builds a pack from the generated stages, resolves the draw with
// MakeNativeCorpusDraw and the real resolver (linkage is folded from the pixel
// metadata, never written by the test), renders a triangle and compares every texel
// with a CPU interpreter of the effective words the resolver returned. Set
// REREVVED_TEST_NATIVE_D3D12=1 to run; with it set, a missing device fails.

#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/d3d12/native_render_frame.h"
#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "gpu/guest_d3d/solid_draw_adapter.h"
#include "native_corpus_controls_fixture.h"
#include "native_corpus_fixture.h"

#include <Windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace rerevved::gpu;
using namespace corpus_fixture;

namespace
{

constexpr std::uint32_t kSize = 1024;
using Color                   = std::array<float, 4>;
using Words                   = std::vector<std::uint32_t>;

constexpr std::array<std::uint32_t, 4> kFetchSlots{ 1, 2, 3, 6 };
constexpr std::uint32_t                kPositionSlot = 4, kSetterSlot = 5;
// The exports of r1 and r2; the setter at kSetterSlot is the third export site.
constexpr std::array<std::uint32_t, 2> kExportSlots{ 7, 8 };
// r0.x times c0.w, exported: the stage's only read of the incoming vertex index.
constexpr std::uint32_t kIndexSlot = 9;
// Dword offsets of the four attributes in a vertex of kVertexStride dwords.
constexpr std::uint32_t kVertexStride = 16, kMaxStride = 24, kOffsetA = 0, kOffsetB = 4, kOffsetC = 8, kOffsetD = 12;
constexpr std::uint32_t kFormatFloat4 = 38;
constexpr std::uint32_t kNoOp0 = 0xC8000000, kNoOp2 = 0x02000000;
// The guest's linkage merges the vertex records (usages 1 to 4: the r1 export,
// the setter, the r2 export and the index export) with the PS inputs in usage order: each
// input takes the first record not below its usage and retargets it to the
// input's register, and every record it skips or leaves is the no-op. The PS
// reads registers 0 and 1, so it has two inputs, one in each.
constexpr std::uint32_t kUsageR1 = 0x001, kUsageSetter = 0x002, kUsageR2 = 0x003, kUsageIndex = 0x004;
using Inputs = std::array<std::uint32_t, 2>;
constexpr Inputs kLinkR1AndR2{ kUsageR1, kUsageR2 | 0x100 };
constexpr Inputs kLinkSetterAndR2{ kUsageSetter, kUsageR2 | 0x100 };
constexpr Inputs kLinkR1AndSetter{ kUsageR1, kUsageSetter | 0x100 };
constexpr Inputs kLinkR1AndIndex{ kUsageR1, kUsageIndex | 0x100 };

Color code(float r, float g, float b, float a)
{
    return { r / 255.0F, g / 255.0F, b / 255.0F, a / 255.0F };
}

// Attribute A is the position; B and D are flat colors, C differs per vertex so a
// wrong stride or offset reads another vertex's value.
const std::array<std::array<float, 2>, 3> kPositions{ { { -1, -1 }, { 3, -1 }, { -1, 3 } } };
const Color                               kB = code(51, 102, 153, 204), kD = code(240, 16, 128, 64);
const std::array<Color, 3>                kC{ code(26, 200, 7, 255), code(200, 8, 90, 16), code(8, 120, 250, 128) };

std::array<float, kVertexStride> vertexDwords(std::size_t vertex)
{
    std::array<float, kVertexStride> value{};
    value[kOffsetA + 0] = kPositions[vertex][0];
    value[kOffsetA + 1] = kPositions[vertex][1];
    value[kOffsetA + 3] = 1.0F;
    std::copy(kB.begin(), kB.end(), value.begin() + kOffsetB);
    std::copy(kC[vertex].begin(), kC[vertex].end(), value.begin() + kOffsetC);
    std::copy(kD.begin(), kD.end(), value.begin() + kOffsetD);
    return value;
}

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

Bytes bytesOf(const Words& words)
{
    Bytes bytes(words.size() * 4);
    for (std::size_t i = 0; i < words.size(); ++i)
        putBE(bytes, i * 4, words[i]);
    return bytes;
}

// Guest words of one fetch instruction. A full fetch carries its own stride in
// dwords, a mini fetch inherits the preceding full fetch's.
struct FetchWords
{
    std::uint32_t destination = 0, swizzle = kXyzw, offset = 0;
    bool          mini = false, predicated = false, condition = false;
    std::uint32_t stride = kVertexStride;

    std::array<std::uint32_t, 3> words() const
    {
        return { destination << 12,
                 swizzle | kFormatFloat4 << 16 | std::uint32_t(mini) << 30 | std::uint32_t(predicated) << 31,
                 (mini ? 0U : stride) | offset << 8 | std::uint32_t(condition) << 31 };
    }
};

// A CPU interpreter of the effective vertex words: the guest's fetch addressing
// by the vertex index in r0.x, destination, swizzle, predicate and stride
// inheritance, the position move, the predicate setter and the enabled export
// moves. p0 starts clear, as in the guest's vertex shader, and the setter sets
// it from c0.w. A setter retargeted to an interpolator copies the destination
// it names in the original (o7, never written) into it.
struct VertexOutput
{
    Color                position{};
    std::array<Color, 2> interpolator{};
};

std::int32_t signed23(std::uint32_t value)
{
    return static_cast<std::int32_t>(value << 9) >> 9;
}

bool isNoOp(const Words& words, std::uint32_t slot)
{
    return (words[slot * 3] & ~15U) == kNoOp0 && words[slot * 3 + 1] == 0 && words[slot * 3 + 2] == kNoOp2;
}

// `base` is the stream index of the triangle's first vertex: the host vertex
// index, which the translation starts r0.x with, is base + vertex.
VertexOutput shade(const Words& words, std::size_t vertex, float constantW, std::uint32_t streamStride, std::uint32_t base)
{
    std::vector<float> stream((base + 3) * std::size_t(kMaxStride));
    for (std::size_t v = 0; v < 3; ++v)
        std::ranges::copy(vertexDwords(v), stream.begin() + (base + v) * streamStride);
    std::array<Color, 64> registers{};
    // The hardware's vertex index, which no instruction of the stage writes.
    registers[0][0]              = float(base + vertex);
    std::uint32_t         stride = 0;
    bool                  p0     = false;
    std::array<Color, 16> exported{};
    const auto            runSetter = [&]
    {
        if (isNoOp(words, kSetterSlot))
            return;
        p0                                    = constantW > 0.0F;
        exported[words[kSetterSlot * 3] & 15] = exported[7];
    };
    bool setterRan = false;
    for (const auto slot : kFetchSlots)
    {
        // The setter sits between the first clause and the predicated fetch.
        if (slot > kSetterSlot && !setterRan)
        {
            runSetter();
            setterRan = true;
        }
        const auto w0 = words[slot * 3], w1 = words[slot * 3 + 1], w2 = words[slot * 3 + 2];
        // The predicate decides first: a fetch that does not run changes nothing.
        if (w1 >> 31 && bool(w2 >> 31) != p0)
            continue;
        // A mini fetch keeps the preceding full fetch's stride.
        if (!(w1 >> 30 & 1))
            stride = w2 & 0xFF;
        const auto first = std::int64_t(registers[w0 >> 5 & 63][0]) * stride + signed23(w2 >> 8 & 0x7FFFFF);
        Color      value{};
        for (unsigned c = 0; c < 4; ++c)
            value[c] = stream[std::size_t(first) + c];
        auto& destination = registers[w0 >> 12 & 63];
        for (unsigned c = 0; c < 4; ++c)
        {
            const auto select = w1 >> (c * 3) & 7;
            if (select < 4)
                destination[c] = value[select];
            else if (select == 4)
                destination[c] = 0.0F;
            else if (select == 5)
                destination[c] = 1.0F;
        }
    }
    for (const auto slot : kExportSlots)
        if (!isNoOp(words, slot))
            exported[words[slot * 3] & 15] = registers[words[slot * 3 + 2] >> 16 & 0xFF];
    // The x write mask leaves the other components of the interpolator zero.
    if (!isNoOp(words, kIndexSlot))
        exported[words[kIndexSlot * 3] & 15] = { registers[0][0] * constantW, 0.0F, 0.0F, 0.0F };
    VertexOutput output;
    output.position     = registers[words[kPositionSlot * 3 + 2] >> 16 & 0xFF];
    output.interpolator = { exported[0], exported[1] };
    return output;
}

std::array<std::uint8_t, 4> unorm(const Color& color)
{
    std::array<std::uint8_t, 4> bytes{};
    for (unsigned c = 0; c < 4; ++c)
        bytes[c] = static_cast<std::uint8_t>(std::lround(std::clamp(color[c], 0.0F, 1.0F) * 255.0F));
    return bytes;
}

// ---------------------------------------------------------------------------
// The pack and one draw's inputs.

Bytes arrayBytes(const std::uint8_t* begin, const std::uint8_t* end)
{
    return { begin, end };
}

PackSpec controlsSpec()
{
    PackSpec spec;
    spec.vsCode           = bytesOf(Words(std::begin(corpus_controls::kVertexWords), std::end(corpus_controls::kVertexWords)));
    spec.vsRequirements   = corpus_controls::kVertexRequirements;
    spec.vsReconstruction = corpus_controls::kVertexReconstruction;
    spec.vsVariants       = { { arrayBytes(std::begin(corpus_controls::kVertexDxil), std::end(corpus_controls::kVertexDxil)) } };
    spec.psCode           = bytesOf(Words(std::begin(corpus_controls::kPixelWords), std::end(corpus_controls::kPixelWords)));
    spec.psRequirements   = corpus_controls::kPixelRequirements;
    spec.psVariants       = { { arrayBytes(std::begin(corpus_controls::kPixelDxil), std::end(corpus_controls::kPixelDxil)), {} } };
    return spec;
}

void commonState(std::vector<std::uint32_t>& registers, std::uint32_t streamStride, std::uint32_t vertexCount)
{
    registers[0x2000] = 0x0A000410;
    registers[0x2002] = 0x530;
    registers[0x200F] = 0x04000400;
    registers[0x2082] = 0x04000400;
    registers[0x2100] = 0xFFFFFF;
    registers[0x2104] = 0xF;
    registers[0x210E] = 0;
    registers[0x210F] = std::bit_cast<std::uint32_t>(512.0F);
    registers[0x2110] = std::bit_cast<std::uint32_t>(512.0F);
    registers[0x2111] = std::bit_cast<std::uint32_t>(-512.0F);
    registers[0x2112] = std::bit_cast<std::uint32_t>(512.0F);
    registers[0x2113] = 0x3F800000;
    registers[0x2200] = 0x24F00732;
    // Blend factors one and zero for color and alpha: the shader's color is stored.
    registers[0x2201] = 0x00010001;
    registers[0x2202] = 0x87000000;
    registers[0x2204] = 0x80000;
    // No face culling.
    registers[0x2205] = 0x18000;
    registers[0x2206] = 0x43F;
    registers[0x2208] = 4;
    registers[0x2302] = 4;
    registers[0x2307] = 0xFF000;
    registers[0x2308] = 0xFF100;
    // Vertex fetch constant 0: the stream's address with type 3, and its size in
    // dwords above the big-endian swap mode.
    registers[0x4800] = 0x2003;
    registers[0x4801] = (vertexCount * streamStride) << 2 | 2;
}

// The words an earlier draw's patch left at the four fetch sites; the baseline
// is the stage's own order.
std::array<FetchWords, 4> baseline(std::uint32_t stride = kVertexStride)
{
    return { { { 4, kXyzw, kOffsetA, false, false, false, stride },
               { 1, kXyzw, kOffsetB, false, false, false, stride },
               { 2, kXyzw, kOffsetC, true, false, false, stride },
               { 2, kXyzw, kOffsetD, false, true, true, stride } } };
}

// Everything the draw's view points at stays alive in the case.
struct Draw
{
    std::unique_ptr<NativeCorpusPack> pack = std::make_unique<NativeCorpusPack>();
    gd::SolidDrawInputs               inputs;
    gd::CorpusVertexIdentity          identity;
    gd::CorpusVertexResolution        resolution;
    NativeCorpusDraw                  draw;
    std::uint32_t                     base      = 0;
    std::vector<std::uint32_t>        registers = std::vector<std::uint32_t>(0x5003);
    std::vector<std::uint8_t>         vertices;
    std::vector<std::uint8_t>         indices = { 0, 0, 0, 1, 0, 2 };
    Words                             effective, pixelWords;
    NativeGameplayVertexFetchSpan     fetch;
    NativeGameplayDrawView            view;
    NativeGameplayDrawTarget          target;
    float                             constantW = 1.0F;
    std::uint32_t                     stride    = kVertexStride;
    bool                              made      = false;
    std::string                       makeError;

    // `c0w` is the vertex constant c0.w the guest's literal records leave, which
    // the setter tests. A draw that `mustMake` fails the test when the factory
    // refuses it; otherwise the refusal is left in `makeError`. The triangle's
    // vertices sit at stream indices `streamBase` to `streamBase + 2`, which the
    // draw reaches through the index buffer's `indexOffset` (VGT_INDX_OFFSET): the
    // buffer holds the index minus the offset.
    Draw(const std::filesystem::path& root, const std::array<FetchWords, 4>& fetches, const Inputs& pixelInputs, float c0w = 1.0F, bool mustMake = true, std::uint32_t streamBase = 0, std::uint32_t indexOffset = 0)
    : stride(fetches[0].stride)
    {
        base = streamBase;
        vertices.assign((base + 3) * stride * 4, 0);
        for (std::size_t vertex = 0; vertex < 3; ++vertex)
        {
            indices[vertex * 2]     = 0;
            indices[vertex * 2 + 1] = static_cast<std::uint8_t>(base + vertex - indexOffset);
        }
        NativeCorpusPackOptions options;
        options.prepareVertex = &gd::PrepareCorpusVertexStage;
        std::string error;
        UNSCOPED_INFO(error);
        REQUIRE(LoadNativeCorpusPack(root, *pack, error, options));
        const auto& prepared = pack->PreparedVertexStages()[0];

        // The live words: the original with this draw's fetch words at the sites.
        // No declaration is supplied, so the resolver keeps them as an earlier
        // draw's patch left them.
        Bytes live = prepared.manifest().code;
        REQUIRE(prepared.fetchSlots().size() == kFetchSlots.size());
        for (std::size_t site = 0; site < kFetchSlots.size(); ++site)
        {
            const auto words = fetches[site].words();
            for (std::size_t lane = 0; lane < 3; ++lane)
                putBE(live, (std::size_t(kFetchSlots[site]) * 3 + lane) * 4, words[lane]);
        }
        identity.vertexCode = live;
        identity.vertexMetadata.assign(prepared.metadata().begin(), prepared.metadata().end());
        putBE(identity.vertexMetadata, 0, 0x2C0);
        for (const auto record : prepared.manifest().fetchRecords)
        {
            identity.fetchRecords.resize(identity.fetchRecords.size() + 4);
            putBE(identity.fetchRecords, identity.fetchRecords.size() - 4, record);
        }
        identity.fetchTemplates.assign(prepared.fetchTemplates().begin(), prepared.fetchTemplates().end());
        identity.definitions     = prepared.manifest().definitions;
        identity.definitionsRead = true;

        // Two PS inputs. The program word differs from the vertex stage's, so the
        // guest links: each input's record is retargeted to its register and
        // every other export becomes the no-op.
        inputs.arguments.stride = stride * 4;
        inputs.vertexObject     = 0x50000000;
        inputs.pixelObject      = 0x50001000;
        inputs.pixelCode        = bytesOf(Words(std::begin(corpus_controls::kPixelWords), std::end(corpus_controls::kPixelWords)));
        inputs.pixelMetadata.assign(40, 0);
        putBE(inputs.pixelMetadata, 8, 1);
        putBE(inputs.pixelMetadata, 12, 4);
        putBE(inputs.pixelMetadata, 20, 2U << 5 | 2U);
        putBE(inputs.pixelMetadata, 32, pixelInputs[0]);
        putBE(inputs.pixelMetadata, 36, pixelInputs[1]);

        const auto offsets  = gd::DeclaredFetchOffsets(inputs);
        const bool resolved = gd::ResolveCorpusVertexShader(inputs, identity, pack->PreparedVertexStages(), offsets, inputs.arguments.stride, resolution);
        UNSCOPED_INFO("resolver: " + resolution.error);
        REQUIRE(resolved);
        made = gd::MakeNativeCorpusDraw(*pack, inputs, identity, draw, makeError);
        UNSCOPED_INFO("draw: " + makeError);
        REQUIRE((made || !mustMake));
        if (!made)
            return;
        effective  = wordsOf(resolution.code);
        pixelWords = wordsOf(inputs.pixelCode);
        UNSCOPED_INFO("the draw is made from the words the resolver returned");
        REQUIRE(draw.effectiveDigest() == wordDigest(effective));

        commonState(registers, stride, base + 3);
        registers[0x2102] = indexOffset;
        registers[0x2180] = draw.program();
        registers[0x2181] = draw.context();
        registers[0x2182] = draw.interpolators();
        // The guest's literal records, loaded over the device shadow in guest
        // order: the vertex stage's, then the pixel stage's, each in record order.
        // c0.w of the vertex stage ends at `c0w` after an earlier record that
        // differs; a pixel record at another register does not disturb it.
        const std::vector<std::pair<std::uint32_t, std::uint32_t>> vertexRecords{ { 0x4003, std::bit_cast<std::uint32_t>(7.0F) }, { 0x4003, std::bit_cast<std::uint32_t>(c0w) }, { 0x4401, 0 } };
        const std::vector<std::pair<std::uint32_t, std::uint32_t>> pixelRecords{ { 0x4401, std::bit_cast<std::uint32_t>(0.5F) } };
        UNSCOPED_INFO(error);
        REQUIRE(gd::OverlayShaderLiterals(registers, vertexRecords, pixelRecords, error));
        constantW = std::bit_cast<float>(registers[0x4003]);
        UNSCOPED_INFO("the ordered records leave the last value in c0.w");
        REQUIRE(constantW == c0w);

        for (std::size_t vertex = 0; vertex < 3; ++vertex)
        {
            const auto data = vertexDwords(vertex);
            for (std::size_t dword = 0; dword < kVertexStride; ++dword)
                putBE(vertices, ((base + vertex) * stride + dword) * 4, std::bit_cast<std::uint32_t>(data[dword]));
        }
        target.width       = kSize;
        target.height      = kSize;
        target.sampleCount = 1;
        target.sampleMask  = 1;
        target.viewport    = { 0, 0, float(kSize), float(kSize), 0, 1 };
        target.scissor     = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };

        fetch                = { 0, 0x2000, vertices };
        view.registers       = registers;
        view.vertexMicrocode = effective;
        view.pixelMicrocode  = pixelWords;
        view.vertexFetches   = std::span<const NativeGameplayVertexFetchSpan>(&fetch, 1);
        view.indexBytes      = indices;
        view.primitive       = 4;
        view.indexCount      = 3;
        view.indexFormat     = 0;
        view.indexEndian     = 1;
    }
};

// ---------------------------------------------------------------------------
// Frame and comparison.

NativeRenderFrame frameOf(NativeDrawReplayRecipe draw)
{
    NativeRenderFrame frame;
    frame.textures.push_back({ 1, kSize, kSize, NativeDrawReplayTextureFormat::Rgba8, 1 });
    NativeRenderFramePass pass;
    pass.target = { kSize, kSize, 1, NativeDrawReplayTargetFormat::Rgba8, 0, 0x4C0 };
    NativeRenderFramePass::Clear clear;
    clear.rectangle = { 0, 0, std::int32_t(kSize), std::int32_t(kSize) };
    clear.color = clear.depth = clear.stencil = true;
    clear.depthValue                          = 1.0F;
    // A color no case expects, so an undrawn texel is not mistaken for zero.
    clear.colorValue[0] = clear.colorValue[2] = 1.0F;
    pass.clears.push_back(clear);
    pass.draws.push_back(std::move(draw));
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width = resolve.height = kSize;
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    frame.outputTextureId = 1;
    frame.retainOnly = frame.returnRawOutput = true;
    return frame;
}

// Every texel against the interpolated CPU shade of the three vertices. Texel
// centers lie inside the triangle (-1,-1), (3,-1), (-1,3); the tolerance is one
// code for interpolation arithmetic. A case that states each vertex's
// interpolator checks the oracle itself, so a misreading shared with the
// renderer cannot pass.
using Expected = std::array<Color, 2> (*)(std::size_t);

void compare(const char* name, NativeRendererD3D12& renderer, Draw& drawCase, Expected expected)
{
    NativeDrawReplayRecipe recipe;
    std::string            error;
    const bool             built = BuildNativeCorpusDrawRecipe(drawCase.view, drawCase.draw, drawCase.target, recipe, error);
    UNSCOPED_INFO(std::string(name) + " recipe: " + error);
    REQUIRE(built);
    auto       frame     = frameOf(std::move(recipe));
    const bool validated = ValidateNativeRenderFrame(frame, error);
    UNSCOPED_INFO(std::string(name) + " frame validation: " + error);
    REQUIRE(validated);
    const auto result = renderer.SubmitRenderFrame(std::move(frame));
    UNSCOPED_INFO(std::string(name) + " frame: " + result.error);
    REQUIRE((result.success && result.rawRowPitch == kSize * 4 && result.rawOutput.size() == std::size_t(kSize) * kSize * 4));

    std::array<VertexOutput, 3> shaded;
    for (std::size_t vertex = 0; vertex < 3; ++vertex)
    {
        shaded[vertex] = shade(drawCase.effective, vertex, drawCase.constantW, drawCase.stride, drawCase.base);
        if (expected)
        {
            const auto want = expected(vertex);
            UNSCOPED_INFO(std::string(name) + ": the oracle's interpolator at vertex " + std::to_string(vertex));
            for (unsigned slot = 0; slot < 2; ++slot)
                for (unsigned c = 0; c < 4; ++c)
                    REQUIRE(shaded[vertex].interpolator[slot][c] == want[slot][c]);
        }
        for (unsigned c = 0; c < 2; ++c)
            REQUIRE(std::abs(shaded[vertex].position[c] - kPositions[vertex][c]) < 1e-6F);
    }
    std::size_t mismatches = 0;
    std::string first;
    for (std::uint32_t y = 0; y < kSize; ++y)
        for (std::uint32_t x = 0; x < kSize; ++x)
        {
            const float ndcX = (float(x) + 0.5F) / (kSize / 2) - 1.0F, ndcY = 1.0F - (float(y) + 0.5F) / (kSize / 2);
            const float l1 = (ndcX + 1.0F) / 4.0F, l2 = (ndcY + 1.0F) / 4.0F, l0 = 1.0F - l1 - l2;
            // The pixel stage's color is the larger of its two interpolated inputs.
            Color color{};
            for (unsigned c = 0; c < 4; ++c)
            {
                float larger = 0.0F;
                for (unsigned input = 0; input < 2; ++input)
                    larger = std::max(larger, l0 * shaded[0].interpolator[input][c] + l1 * shaded[1].interpolator[input][c] + l2 * shaded[2].interpolator[input][c]);
                color[c] = larger;
            }
            const auto  want  = unorm(color);
            const auto* texel = result.rawOutput.data() + (std::size_t(y) * kSize + x) * 4;
            bool        same  = true;
            for (unsigned c = 0; c < 4; ++c)
                same = same && std::abs(int(texel[c]) - int(want[c])) <= 1;
            if (!same && !mismatches++)
                first = std::format(" first at ({},{}): got {} {} {} {}, expected {} {} {} {}", x, y, texel[0], texel[1], texel[2], texel[3], want[0], want[1], want[2], want[3]);
        }
    UNSCOPED_INFO(std::format("{}: {} texels differ{}", name, mismatches, first));
    REQUIRE(mismatches == 0);
}

// Disabled exports leave the stage's no-op words; a linked export keeps its
// source and takes a PS register.
struct Links
{
    bool r1, setter, r2, index = false;
};

void checkLinkage(const Draw& drawCase, const Links& links)
{
    const auto& words  = drawCase.effective;
    const auto  linked = [&](std::uint32_t slot, bool expected)
    {
        return expected ? !isNoOp(words, slot) && (words[slot * 3] & 15) < 2 : isNoOp(words, slot);
    };
    UNSCOPED_INFO("only the records the PS inputs name are retargeted to the PS registers; the others are no-ops");
    REQUIRE((linked(7, links.r1) && linked(kSetterSlot, links.setter) && linked(8, links.r2) && linked(kIndexSlot, links.index)));
}

void runD3D12()
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
    {
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to run the corpus control checks");
    }
    UNSCOPED_INFO("REREVVED_TEST_NATIVE_D3D12=1 requires a D3D12 device");
    REQUIRE(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr)));
    NativeRendererD3D12 renderer;
    std::string         error;
    UNSCOPED_INFO("native stream: " + error);
    REQUIRE(renderer.StartDrawStream(error));
    try
    {
        const auto root = freshRoot("rerevved-corpus-controls");
        writeSpecPack(root, controlsSpec());
        const auto run = [&](const char* name, const std::array<FetchWords, 4>& fetches, const Inputs& inputs, const Links& links, Expected expected, float c0w = 1.0F, std::uint32_t streamBase = 0, std::uint32_t indexOffset = 0)
        {
            Draw drawCase(root, fetches, inputs, c0w, true, streamBase, indexOffset);
            checkLinkage(drawCase, links);
            compare(name, renderer, drawCase, expected);
        };
        // A draw the factory must refuse, with the reason.
        const auto refused = [&](const char* name, const std::array<FetchWords, 4>& fetches, const Inputs& inputs, const char* reason)
        {
            Draw drawCase(root, fetches, inputs, 1.0F, false);
            UNSCOPED_INFO(std::string(name) + ": " + (drawCase.made ? "made" : drawCase.makeError));
            REQUIRE((!drawCase.made && drawCase.makeError == reason));
        };
        constexpr Expected
            // r1 is B and r2 the mini fetch's C, interpolated per vertex.
            bAndC = [](std::size_t vertex)
        {
            return std::array<Color, 2>{ kB, kC[vertex] };
        },
            // The predicated fetch ran: r2 is D.
            bAndD = [](std::size_t)
        {
            return std::array<Color, 2>{ kB, kD };
        },
            // A setter linked to an interpolator copies the unwritten o7 into it.
            zeroAndD = [](std::size_t)
        {
            return std::array<Color, 2>{ Color{}, kD };
        },
            zeroAndC = [](std::size_t vertex)
        {
            return std::array<Color, 2>{ Color{}, kC[vertex] };
        },
            bAndZero = [](std::size_t)
        {
            return std::array<Color, 2>{ kB, Color{} };
        };

        // The r1 and r2 exports are linked and the setter is the disabled no-op.
        // Site 3 is predicated on p0 set and would replace r2 with D; had the
        // disabled setter run, c0.w > 0 would have set p0.
        run("setter disabled leaves p0 clear", baseline(), kLinkR1AndR2, { true, false, true }, bAndC);

        // The setter is linked (and runs), so c0.w decides p0 for site 3.
        run("setter linked sets p0 from c0.w > 0", baseline(), kLinkSetterAndR2, { false, true, true }, zeroAndD);
        run("setter linked clears p0 from c0.w = 0", baseline(), kLinkSetterAndR2, { false, true, true }, zeroAndC, 0.0F);
        // A fetch predicated on p0 clear is skipped once the setter set p0.
        auto skippedOnSet = baseline();
        skippedOnSet[3]   = { 2, kXyzw, kOffsetD, false, true, false };
        run("predicated-on-clear fetch skipped under p0 set", skippedOnSet, kLinkSetterAndR2, { false, true, true }, zeroAndC);
        run("setter and r1 linked", baseline(), kLinkR1AndSetter, { true, true, false }, bAndZero);

        // With the setter disabled p0 stays clear: a fetch predicated on clear runs,
        // and an unpredicated one always runs. Both replace r2 with D.
        auto runsOnClear = baseline();
        runsOnClear[3]   = { 2, kXyzw, kOffsetD, false, true, false };
        run("predicated fetch runs on p0 clear", runsOnClear, kLinkR1AndR2, { true, false, true }, bAndD);
        auto unpredicated = baseline();
        unpredicated[3]   = { 2, kXyzw, kOffsetD };
        run("unpredicated fetch", unpredicated, kLinkR1AndR2, { true, false, true }, bAndD);

        // Two plain fetches write r1 at different places: the later one's value is the
        // one exported, and r2 (the skipped predicated fetch's register) stays zero.
        auto sharedRegister = baseline();
        sharedRegister[2]   = { 1, kXyzw, kOffsetC };
        run("plain fetches into one register", sharedRegister, kLinkR1AndR2, { true, false, true }, [](std::size_t vertex)
            {
                return std::array<Color, 2>{ kC[vertex], Color{} };
            });

        // The guest sort moves whole instructions: site 0 now fetches B into r1 and
        // site 1 the position into r4, so each site's controls and attribute come
        // from the instruction that landed there.
        auto reordered = baseline();
        reordered[0]   = { 1, kXyzw, kOffsetB };
        reordered[1]   = { 4, kXyzw, kOffsetA };
        run("reordered fetches", reordered, kLinkR1AndR2, { true, false, true }, bAndC);

        // The stream's stride is the full fetches' own: a stride past the 16 dwords
        // of attributes leaves padding between vertices, and the mini fetch after
        // the full fetch inherits it.
        run("padded stream stride", baseline(20), kLinkR1AndR2, { true, false, true }, bAndC);
        auto reorderedPadded = baseline(24);
        reorderedPadded[0]   = { 1, kXyzw, kOffsetB, false, false, false, 24 };
        reorderedPadded[1]   = { 4, kXyzw, kOffsetA, false, false, false, 24 };
        run("reordered fetches at stride 24", reorderedPadded, kLinkR1AndR2, { true, false, true }, bAndC);

        // A full fetch that p0 skips (p0 is clear) before the mini fetch: its layout
        // equals the unconditional one's, so the mini fetch's stride is the same
        // whichever ran, and r1 stays unwritten.
        auto skippedFull = baseline();
        skippedFull[1]   = { 1, kXyzw, kOffsetB, false, true, true };
        run("skipped full fetch with the same layout before a mini fetch", skippedFull, kLinkR1AndR2, { true, false, true }, [](std::size_t vertex)
            {
                return std::array<Color, 2>{ Color{}, kC[vertex] };
            });
        // With another stride the mini fetch's layout depends on p0, which the
        // converter cannot know: refused rather than modeled.
        auto differing = skippedFull;
        differing[1]   = { 1, kXyzw, kOffsetB, false, true, true, 20 };
        refused("skippable full fetch with another stride before a mini fetch", differing, kLinkR1AndR2, "corpus_mini_fetch_inheritance");

        // Destination swizzle: x, zero, one, keep (r1 was zero).
        auto swizzled = baseline();
        swizzled[1]   = { 1, 0U | 4U << 3 | 5U << 6 | 7U << 9, kOffsetB };
        run("swizzle with zero, one and keep", swizzled, kLinkR1AndR2, { true, false, true }, nullptr);

        // The stage reads the incoming r0.x, which the translation starts as each
        // vertex's index (r0.x times c0.w reaches the color's x). The first draw's
        // indices are 0, 1 and 2; the second's are 1, 2 and 3; in the third the
        // buffer holds 1, 2 and 3 and VGT_INDX_OFFSET adds 4, so the vertices are
        // 5, 6 and 7. The fetches address the same indices.
        const Links indexLinks{ true, false, false, true };
        run("vertex index from zero", baseline(), kLinkR1AndIndex, indexLinks, [](std::size_t vertex)
            {
                return std::array<Color, 2>{ kB, Color{ float(vertex) * 0.25F, 0, 0, 0 } };
            },
            0.25F);
        run("nonzero vertex indices", baseline(), kLinkR1AndIndex, indexLinks, [](std::size_t vertex)
            {
                return std::array<Color, 2>{ kB, Color{ float(1 + vertex) * 0.25F, 0, 0, 0 } };
            },
            0.25F,
            1);
        run("vertex indices offset by VGT_INDX_OFFSET", baseline(), kLinkR1AndIndex, indexLinks, [](std::size_t vertex)
            {
                return std::array<Color, 2>{ kB, Color{ float(5 + vertex) * 0.125F, 0, 0, 0 } };
            },
            0.125F,
            5,
            4);
    }
    catch (...)
    {
        renderer.Shutdown();
        throw;
    }
    renderer.Shutdown();
    std::cout << "Translated fetch and export controls match the guest patch model on D3D12: reordered fetches, mini-fetch inheritance, per-fetch strides, predicates, swizzles, linkage-retargeted and disabled exports, the incoming vertex index in r0.x\n";
}

} // namespace

TEST_CASE("native_corpus_controls_d3d12", "[ctest][release-smoke][native-corpus-controls][native_gpu][timeout-120]")
{
    runD3D12();
}
