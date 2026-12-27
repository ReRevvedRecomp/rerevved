#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <rex/crypto/sha256.h>

using namespace rerevved::gpu::guest_d3d;

namespace
{

using Bytes = std::vector<std::uint8_t>;

void put(Bytes& bytes, std::size_t offset, std::uint32_t value)
{
    for (unsigned c = 0; c < 4; ++c)
        bytes[offset + c] = static_cast<std::uint8_t>(value >> (24 - c * 8));
}

std::uint32_t get(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

std::uint32_t slotWord(std::span<const std::uint8_t> code, unsigned slot, unsigned lane)
{
    return get(code, slot * 12 + lane * 4);
}

void setSlot(Bytes& code, unsigned slot, std::array<std::uint32_t, 3> words)
{
    for (unsigned lane = 0; lane < 3; ++lane)
        put(code, slot * 12 + lane * 4, words[lane]);
}

// A control-flow exec clause (opcode 1): address, instruction count and the
// per-instruction fetch bits.
std::uint64_t exec(std::uint32_t address, std::uint32_t count, std::uint32_t sequence)
{
    return (std::uint64_t(1) << 44) | (std::uint64_t(sequence) << 16) | (std::uint64_t(count) << 12) | address;
}

void setPair(Bytes& code, unsigned slot, std::uint64_t first, std::uint64_t second)
{
    setSlot(code, slot, { std::uint32_t(first), std::uint32_t(first >> 32) | std::uint32_t(second) << 16, std::uint32_t(second >> 16) });
}

// A vertex fetch template: destination register and a destination swizzle of
// 3 bits per component (X..W are 0..3, 4 Zero, 5 One, 7 Keep).
std::array<std::uint32_t, 3> fetchTemplate(std::uint32_t destination, std::uint32_t swizzle, std::uint32_t w1High = 0, std::uint32_t w2High = 0)
{
    return { (1U << 19) | (destination << 12), swizzle | w1High, w2High };
}

constexpr std::uint32_t kXyzw = 0x688;

// 11 slots: control flow in slots 0..2, vertex fetches at 3, 6 and 7, export
// instructions (ALU word 0 bit 15) at 8 and 9, other ALU at 4, 5 and 10.
Bytes originalCode(std::uint32_t colorTemplateW1High = 0, std::uint32_t colorTemplateW2High = 0, std::uint32_t uvDestination = 2)
{
    Bytes code(132);
    setPair(code, 0, exec(3, 1, 1), exec(4, 2, 0));
    setPair(code, 1, exec(6, 2, 5), exec(8, 3, 0));
    setSlot(code, 3, fetchTemplate(1, kXyzw));
    setSlot(code, 4, { 0x11111111, 0x22222222, 0x33333333 });
    setSlot(code, 5, { 0x44444444, 0x55555555, 0x66666666 });
    setSlot(code, 6, fetchTemplate(uvDestination, 0x6A8));
    setSlot(code, 7, fetchTemplate(3, kXyzw, colorTemplateW1High, colorTemplateW2High));
    setSlot(code, 8, { 0xC80A8005, 0x0B0B0B01, 0x0C0C0C01 });
    setSlot(code, 9, { 0xC80C8006, 0x0B0B0B02, 0x0C0C0C02 });
    setSlot(code, 10, { 0x77777777, 0x88888888, 0x99999999 });
    return code;
}

// Synthetic literal definitions: a header, one float record, no int4 records.
CorpusVertexDefinitions testDefinitions(std::uint32_t floatBits = 0x3F800000)
{
    CorpusVertexDefinitions definitions;
    definitions.present = true;
    definitions.header  = { 0x10, 0x20, 0x30, 0x40 };
    definitions.floats.push_back({ 4, { floatBits, 0, 0, 0 } });
    return definitions;
}

// Records: a position, then a UV and color group. The 0x100000 flag on records 1
// and 2 makes the patch sort the group by declared offset.
CorpusVertexStage makeStage(std::string id, const Bytes& code, std::uint32_t headerWord3 = 0)
{
    CorpusVertexStage stage;
    stage.id           = std::move(id);
    stage.code         = code;
    stage.wordDigest   = IndexedBufferMicrocodeWordDigest(code);
    stage.header       = { 0, std::uint32_t(code.size()), 0x00130001, headerWord3, 0, 0x0841, 1, 3, 1 };
    stage.fieldWords   = { 0x290 };
    stage.fetchRecords = { 0x00000003, 0x00104006, 0x0010B007 };
    // Interpolators: usage 5 register 0 with list 0, usage 0xB register 2 with list 2.
    stage.interpolators = { 0x00000050, 0x000202B0 };
    stage.linkageLists  = { { 0x1008 }, { 0x1009 } };
    stage.definitions   = testDefinitions();
    return stage;
}

PreparedCorpusVertexStage prepare(const CorpusVertexStage& manifest)
{
    PreparedCorpusVertexStage stage;
    std::string               error;
    const bool                ok = PrepareCorpusVertexStage(manifest, stage, error);
    UNSCOPED_INFO("prepare: " + error);
    REQUIRE(ok);
    REQUIRE(stage.prepared());
    return stage;
}

PreparedCorpusVertexStage preparedStage(std::string id, const Bytes& code, std::uint32_t headerWord3 = 0)
{
    return prepare(makeStage(std::move(id), code, headerWord3));
}

struct Layout
{
    std::uint32_t stride, uvOffset, colorOffset;
};

constexpr Layout kLayoutA{ 28, 16, 24 };
// The color element precedes the UV element, so the group sort swaps them.
constexpr Layout kLayoutB{ 28, 24, 16 };

// The vertex declaration of a layout: position, UV and color elements.
Bytes declarationFor(const Layout& layout)
{
    Bytes                                             declaration(36);
    const std::array<std::array<std::uint32_t, 4>, 3> elements{ { { 0, 0x00130456, 0, 0 }, { layout.uvOffset, 0x002C0445, 4, 0 }, { layout.colorOffset, 0x003A2009, 11, 0 } } };
    for (unsigned i = 0; i < 3; ++i)
    {
        put(declaration, i * 12, elements[i][0]);
        put(declaration, i * 12 + 4, elements[i][1]);
        declaration[i * 12 + 9]  = static_cast<std::uint8_t>(elements[i][2]);
        declaration[i * 12 + 10] = static_cast<std::uint8_t>(elements[i][3]);
    }
    return declaration;
}

// Swizzle table: entries 0..3 mask the four 3-bit component fields the fetch
// patch folds at shifts 13, 10, 7 and 4 (PatchVertexFetch); entries 4, 5 and 7
// pass Zero, One and Keep through in the low swizzle bits, and entry 6 is unused.
Bytes swizzleTable()
{
    constexpr std::array<std::uint16_t, 8> table{ 7U << 13, 7U << 10, 7U << 7, 7U << 4, 0x8, 0xA, 0x0, 0xE };
    Bytes                                  bytes(16);
    for (unsigned i = 0; i < 8; ++i)
    {
        bytes[i * 2]     = static_cast<std::uint8_t>(table[i] >> 8);
        bytes[i * 2 + 1] = static_cast<std::uint8_t>(table[i]);
    }
    return bytes;
}

// Component sizes in dwords for the three synthetic format codes.
Bytes formatTable()
{
    Bytes bytes(64);
    bytes[22] = 3;
    bytes[5]  = 2;
    bytes[9]  = 1;
    return bytes;
}

// The draw's guest view of a stage: its metadata (word 0 is a layout offset
// the guest sets differently), templates, records and this layout's declaration.
SolidDrawInputs drawInputs(const PreparedCorpusVertexStage& stage, const Layout& layout, bool linked)
{
    SolidDrawInputs in;
    in.arguments.stride   = layout.stride;
    in.declarationAddress = 0x40000000;
    in.vertexObject       = 0x50000000;
    in.pixelObject        = linked ? 0x50001000 : 0;
    in.vertexCode         = stage.manifest().code;
    in.vertexMetadata.assign(stage.metadata().begin(), stage.metadata().end());
    put(in.vertexMetadata, 0, 0x2C0);
    in.fetchTemplates.assign(stage.fetchTemplates().begin(), stage.fetchTemplates().end());
    for (const auto record : stage.manifest().fetchRecords)
    {
        in.fetchRecords.resize(in.fetchRecords.size() + 4);
        put(in.fetchRecords, in.fetchRecords.size() - 4, record);
    }
    if (linked)
    {
        // One PS input, usage 5 in register 3: the usage 0xB export is unused.
        in.pixelMetadata.resize(36);
        put(in.pixelMetadata, 20, 0x0021);
        put(in.pixelMetadata, 32, 0x00000350);
    }
    in.declaration  = declarationFor(layout);
    in.swizzleTable = swizzleTable();
    in.formatTable  = formatTable();
    return in;
}

// What the existing patch model makes of `original` for this draw: the words
// guest memory holds after the guest patched them, or the host replay of them.
Bytes patchedBy(const PreparedCorpusVertexStage& stage, const SolidDrawInputs& draw)
{
    auto in             = draw;
    in.vertexCode       = stage.manifest().code;
    const auto offsets  = DeclaredFetchOffsets(in);
    const auto identity = MemoizedVertexShaderIdentity(in, offsets, bool(in.pixelObject), in.arguments.stride);
    UNSCOPED_INFO("reference patch: " + identity->error);
    REQUIRE(identity->ok);
    return identity->code;
}

// The identity of a draw whose words, metadata, records and templates are the
// draw inputs' own; no definitions means the table was never read.
CorpusVertexIdentity identityOf(const SolidDrawInputs& draw, const CorpusVertexDefinitions* definitions)
{
    CorpusVertexIdentity identity;
    identity.vertexCode      = draw.vertexCode;
    identity.vertexMetadata  = draw.vertexMetadata;
    identity.fetchRecords    = draw.fetchRecords;
    identity.fetchTemplates  = draw.fetchTemplates;
    identity.definitionsRead = definitions != nullptr;
    if (definitions)
        identity.definitions = *definitions;
    return identity;
}

CorpusVertexResolution resolve(const SolidDrawInputs& draw, const CorpusVertexIdentity& identity, std::span<const PreparedCorpusVertexStage> corpus)
{
    CorpusVertexResolution resolution;
    const auto             offsets = DeclaredFetchOffsets(draw);
    const bool             ok      = ResolveCorpusVertexShader(draw, identity, corpus, offsets, draw.arguments.stride, resolution);
    UNSCOPED_INFO("resolution error: " + resolution.error);
    REQUIRE(ok == resolution.ok);
    return resolution;
}

CorpusVertexResolution resolve(const SolidDrawInputs& draw, std::span<const PreparedCorpusVertexStage> corpus, const CorpusVertexDefinitions* definitions)
{
    return resolve(draw, identityOf(draw, definitions), corpus);
}

CorpusVertexResolution resolve(const SolidDrawInputs& draw, std::span<const PreparedCorpusVertexStage> corpus)
{
    const auto definitions = testDefinitions();
    return resolve(draw, corpus, &definitions);
}

bool refusedAs(const CorpusVertexResolution& resolution, const char* reason)
{
    return !resolution.ok && resolution.error == reason && resolution.code.empty() && resolution.fetches.empty();
}

// Guest memory as a set of byte regions; a read must lie inside one.
struct SparseMemory
{
    std::map<std::uint64_t, Bytes> regions;
    mutable unsigned               reads = 0;

    // The same memory with the in-place view a caller's snapshot offers.
    ReadMemory viewed() const
    {
        auto read = reader();
        read.view = [this](std::uint64_t address, std::uint64_t size, bool) -> std::span<const std::uint8_t>
        {
            for (const auto& [base, bytes] : regions)
                if (address >= base && address + size <= base + bytes.size())
                    return std::span(bytes).subspan(address - base, size);
            return {};
        };
        return read;
    }

    ReadMemory reader() const
    {
        ReadMemory read = [this](std::uint64_t address, std::uint64_t size, bool) -> GuestBytes
        {
            ++reads;
            for (const auto& [base, bytes] : regions)
                if (address >= base && address + size <= base + bytes.size())
                {
                    const auto first = bytes.begin() + static_cast<std::ptrdiff_t>(address - base);
                    return GuestBytes(Bytes(first, first + static_cast<std::ptrdiff_t>(size)));
                }
            return GuestBytes{};
        };
        return read;
    }
};

} // namespace

TEST_CASE("corpus_vs_guest_creation", "[ctest][native-draw-shader-words]")
{
    const auto  original     = preparedStage("guest", originalCode());
    auto        manifest     = original.manifest();
    const auto& code         = original.manifest().code;
    manifest.guestCodeDigest = rex::crypto::sha256(std::string_view(reinterpret_cast<const char*>(code.data()), code.size()));
    manifest.code.clear();
    auto unrelated = manifest;
    unrelated.fieldWords[0] ^= 1;
    unrelated.guestCodeDigest = std::string(64, 'a');
    const std::array corpus{ prepare(manifest), prepare(unrelated) };
    auto             draw     = drawInputs(original, kLayoutA, true);
    const auto       expected = patchedBy(original, draw);
    draw.vertexCode           = patchedBy(original, drawInputs(original, kLayoutB, true));
    REQUIRE(!corpus.front().active());
    REQUIRE(refusedAs(resolve(draw, corpus), "guest_vertex_shader_pending"));

    SparseMemory            memory;
    constexpr std::uint32_t address   = 0x2000;
    auto&                   container = memory.regions[address];
    container.resize(88);
    put(container, 0, 0x102A1101);
    put(container, 4, 80);
    put(container, 8, static_cast<std::uint32_t>(code.size() + 8));
    put(container, 24, 40);
    put(container, 40, 8);
    put(container, 44, static_cast<std::uint32_t>(code.size()));
    container.insert(container.end(), code.begin(), code.end());
    std::string error;
    const auto  bind = [&]
    {
        return BindGuestVertexShader(address, memory.reader(), corpus, error);
    };

    SECTION("the game can patch or release its container after creation")
    {
        REQUIRE(bind());
        const auto* active = corpus.front().active();
        REQUIRE(active);
        REQUIRE(bind());
        REQUIRE(corpus.front().active() == active);
        container.clear();
        const auto result = resolve(draw, corpus);
        REQUIRE(result.ok);
        CHECK(result.code == expected);
        CHECK(result.originalDigest == original.manifest().wordDigest);
        draw.vertexCode[4 * 12] ^= 1;
        CHECK(refusedAs(resolve(draw, corpus), "mutation_outside_patch_site"));
    }
    SECTION("a bad extent or unknown code cannot populate the stage")
    {
        put(container, 40, 12);
        CHECK_FALSE(bind());
        CHECK(error == "guest_vertex_code_extent");
        put(container, 40, 8);
        container.back() ^= 1;
        CHECK_FALSE(bind());
        CHECK(error == "guest_vertex_shader_unknown");
        CHECK_FALSE(corpus.front().active());
        container.pop_back();
        CHECK_FALSE(bind());
        CHECK(error == "guest_vertex_container_unreadable");
    }
    SECTION("simultaneous creations publish the same immutable stage")
    {
        auto                             second = memory;
        const PreparedCorpusVertexStage* seen   = nullptr;
        const auto                       create = [&]
        {
            std::string reason;
            if (BindGuestVertexShader(address, second.reader(), corpus, reason))
                seen = corpus.front().active();
        };
        std::thread worker(create);
        const bool  bound = bind();
        worker.join();
        REQUIRE(bound);
        REQUIRE(seen == corpus.front().active());
        REQUIRE(resolve(draw, corpus).code == expected);
    }
}

TEST_CASE("corpus_vs_unpatched_words", "[ctest][native-draw-shader-words]")
{
    const auto       stage = preparedStage("a", originalCode());
    const auto       other = preparedStage("other", []
                                           {
                                         auto code = originalCode();
                                         setSlot(code, 5, { 1, 2, 3 });
                                         return code;
                                           }());
    const std::array corpus{ stage, other };
    const auto       draw       = drawInputs(stage, kLayoutA, false);
    const auto       resolution = resolve(draw, corpus);
    const auto&      code       = stage.manifest().code;
    UNSCOPED_INFO("words equal to the original digest resolve as the original");
    REQUIRE((resolution.ok && resolution.match == CorpusVertexMatch::ExactOriginal && resolution.id == "a" && resolution.candidate == 0 && resolution.originalDigest == stage.manifest().wordDigest));
    UNSCOPED_INFO("a stage that differs outside the patch sites is told apart by its words");
    REQUIRE((resolve(drawInputs(other, kLayoutA, false), corpus).id == "other"));
    UNSCOPED_INFO("the effective words are the fetch patch of the original for this layout");
    REQUIRE((resolution.code == patchedBy(stage, draw) && resolution.code != code));
    REQUIRE(resolution.effectiveDigest == IndexedBufferMicrocodeWordDigest(resolution.code));
    UNSCOPED_INFO("only the three fetch slots change");
    for (unsigned slot = 0; slot < 11; ++slot)
        REQUIRE((slot == 3 || slot == 6 || slot == 7 || std::ranges::equal(std::span(resolution.code).subspan(slot * 12, 12), std::span(code).subspan(slot * 12, 12))));

    UNSCOPED_INFO("fetch controls: record order, original destinations and swizzle, no predicate");
    REQUIRE(resolution.fetches.size() == 3);
    const std::array<std::uint32_t, 3> slots{ 3, 6, 7 }, registers{ 1, 2, 3 };
    for (std::uint32_t i = 0; i < 3; ++i)
    {
        const auto& control = resolution.fetches[i];
        REQUIRE((control.slot == slots[i] && control.sourceRecord == i && control.declarationElement == i && control.destinationRegister == registers[i]));
        REQUIRE((!control.predicated && !control.predicateCondition));
    }
    UNSCOPED_INFO("the synthetic types and table leave known swizzles; Zero, One and Keep pass through");
    REQUIRE((slotWord(resolution.code, 3, 1) & 0xFFF) == 0x688);
    REQUIRE(resolution.fetches[0].destinationSwizzle == std::array{ FetchComponent::X, FetchComponent::Y, FetchComponent::Z, FetchComponent::W });
    REQUIRE((slotWord(resolution.code, 6, 1) & 0xFFF) == 0xB28);
    REQUIRE(resolution.fetches[1].destinationSwizzle == std::array{ FetchComponent::X, FetchComponent::One, FetchComponent::Zero, FetchComponent::One });
    REQUIRE((slotWord(resolution.code, 7, 1) & 0xFFF) == 0xE88);
    REQUIRE(resolution.fetches[2].destinationSwizzle == std::array{ FetchComponent::X, FetchComponent::Y, FetchComponent::Z, FetchComponent::Keep });
}

TEST_CASE("corpus_vs_stale_and_current_layout_words", "[ctest][native-draw-shader-words]")
{
    const auto       stage = preparedStage("a", originalCode(0x80000000, 0x80000000));
    const std::array corpus{ stage };
    const auto       drawA = drawInputs(stage, kLayoutA, false), drawB = drawInputs(stage, kLayoutB, false);
    const auto       wantA = patchedBy(stage, drawA), staleForB = patchedBy(stage, drawB);
    UNSCOPED_INFO("layouts A and B patch the same record slots differently");
    REQUIRE((wantA != staleForB && wantA != stage.manifest().code));

    auto stale           = drawA;
    stale.vertexCode     = staleForB;
    const auto fromStale = resolve(stale, corpus);
    UNSCOPED_INFO("guest words patched for another layout restore to the original and replay for this one");
    REQUIRE((fromStale.ok && fromStale.match == CorpusVertexMatch::Reconstructed && fromStale.code == wantA && fromStale.originalDigest == stage.manifest().wordDigest));

    auto current           = drawA;
    current.vertexCode     = wantA;
    const auto fromCurrent = resolve(current, corpus);
    UNSCOPED_INFO("words already patched for this layout resolve to the same effective words");
    REQUIRE((fromCurrent.ok && fromCurrent.match == CorpusVertexMatch::Reconstructed && fromCurrent.code == wantA && fromCurrent.effectiveDigest == fromStale.effectiveDigest));
    REQUIRE((resolve(drawA, corpus).code == wantA));

    UNSCOPED_INFO("a draw whose layout sorts the group moves the predicated color instruction to the UV slot");
    auto swapped       = drawB;
    swapped.vertexCode = wantA;
    const auto sorted  = resolve(swapped, corpus);
    REQUIRE((sorted.ok && sorted.code == staleForB));
    REQUIRE((sorted.fetches[1].slot == 6 && sorted.fetches[1].sourceRecord == 2 && sorted.fetches[1].declarationElement == 2 && sorted.fetches[1].predicated && sorted.fetches[1].predicateCondition));
    REQUIRE((sorted.fetches[2].slot == 7 && sorted.fetches[2].sourceRecord == 1 && sorted.fetches[2].declarationElement == 1 && !sorted.fetches[2].predicated));
    UNSCOPED_INFO("each moved instruction keeps its own destination register");
    REQUIRE((sorted.fetches[1].destinationRegister == 3 && sorted.fetches[2].destinationRegister == 2));
    UNSCOPED_INFO("the unsorted layout leaves the predicate on the color slot");
    const auto unsorted = resolve(drawA, corpus);
    REQUIRE((unsorted.fetches[2].sourceRecord == 2 && unsorted.fetches[2].predicated && !unsorted.fetches[1].predicated));
}

TEST_CASE("corpus_vs_linkage_replay", "[ctest][native-draw-shader-words]")
{
    const auto       stage = preparedStage("a", originalCode());
    const std::array corpus{ stage };
    const auto       draw = drawInputs(stage, kLayoutA, true);
    const auto       want = patchedBy(stage, draw);
    UNSCOPED_INFO("the used export takes the PS register, the unused one becomes the no-op");
    REQUIRE((slotWord(want, 8, 0) == 0xC80A8003 && slotWord(want, 8, 1) == 0x0B0B0B01 && slotWord(want, 8, 2) == 0x0C0C0C01));
    REQUIRE((slotWord(want, 9, 0) == 0xC8000000 && slotWord(want, 9, 1) == 0 && slotWord(want, 9, 2) == 0x02000000));

    const auto fresh = resolve(draw, corpus);
    UNSCOPED_INFO("unpatched words replay linkage and the fetch patch");
    REQUIRE((fresh.ok && fresh.match == CorpusVertexMatch::ExactOriginal && fresh.code == want));

    auto linked       = draw;
    linked.vertexCode = want;
    UNSCOPED_INFO("words the guest linked and patched resolve to the same replay");
    REQUIRE((resolve(linked, corpus).code == want));

    // Linked for another PS: the first export in register 7, the second left alone.
    auto otherLink       = draw;
    otherLink.vertexCode = stage.manifest().code;
    setSlot(otherLink.vertexCode, 8, { 0xC80A8007, 0x0B0B0B01, 0x0C0C0C01 });
    UNSCOPED_INFO("an export destination written for another pixel shader replays the same");
    REQUIRE((resolve(otherLink, corpus).code == want));

    // The guest disabled the second export for one PS and rewrote its
    // destination for another: no-op words with a destination nibble.
    auto rewritten       = draw;
    rewritten.vertexCode = stage.manifest().code;
    setSlot(rewritten.vertexCode, 9, { 0xC8000003, 0, 0x02000000 });
    UNSCOPED_INFO("a disabled export later rewritten replays the same");
    REQUIRE((resolve(rewritten, corpus).code == want));

    UNSCOPED_INFO("a draw without a pixel shader replays no linkage");
    const auto unlinked = resolve(drawInputs(stage, kLayoutA, false), corpus);
    REQUIRE((unlinked.ok && slotWord(unlinked.code, 8, 0) == 0xC80A8005 && slotWord(unlinked.code, 9, 0) == 0xC80C8006));
}

TEST_CASE("corpus_vs_ignores_live_words_at_fetch_sites", "[ctest][native-draw-shader-words]")
{
    const auto       stage = preparedStage("a", originalCode());
    const std::array corpus{ stage };
    const auto       draw = drawInputs(stage, kLayoutA, true);
    const auto       want = patchedBy(stage, draw);

    const auto replaysTheSame = [&](const Bytes& words)
    {
        auto in               = draw;
        in.vertexCode         = words;
        const auto resolution = resolve(in, corpus);
        return resolution.ok && resolution.match == CorpusVertexMatch::Reconstructed && resolution.code == want;
    };
    UNSCOPED_INFO("the patch cannot set a predicate bit no template has, but replay rewrites the site anyway");
    auto words = want;
    put(words, 3 * 12 + 4, slotWord(words, 3, 1) | 0x80000000);
    REQUIRE(replaysTheSame(words));
    UNSCOPED_INFO("nor change a destination register or the constant index it writes");
    words = want;
    put(words, 6 * 12, slotWord(words, 6, 0) ^ (1U << 14));
    REQUIRE(replaysTheSame(words));
    words = stage.manifest().code;
    put(words, 7 * 12, slotWord(words, 7, 0) | (3U << 20));
    REQUIRE(replaysTheSame(words));
    UNSCOPED_INFO("whatever the live words at a fetch site, the effective words are the replay");
    words = want;
    for (const unsigned slot : { 3U, 6U, 7U })
        setSlot(words, slot, { 0xA5A5A5A5, 0x5A5A5A5A, 0x0F0F0F0F });
    REQUIRE(replaysTheSame(words));
}

TEST_CASE("corpus_vs_requires_the_candidates_original_fetch_words", "[ctest][native-draw-shader-words]")
{
    const auto       stage = preparedStage("a", originalCode());
    const std::array corpus{ stage };
    const auto       draw = drawInputs(stage, kLayoutA, false);

    UNSCOPED_INFO("a shader outside the corpus that differs only at a fetch site has other templates");
    const auto outside = preparedStage("outside", originalCode(0, 0, 4));
    auto       foreign = drawInputs(outside, kLayoutA, false);
    foreign.vertexCode = patchedBy(outside, foreign);
    REQUIRE(refusedAs(resolve(foreign, corpus), "no_corpus_candidate"));
    UNSCOPED_INFO("the same shader with the candidate's templates and its own words is the candidate");
    foreign.fetchTemplates = draw.fetchTemplates;
    REQUIRE(resolve(foreign, corpus).id == "a");

    UNSCOPED_INFO("every bit of every live template matters");
    for (std::size_t offset = 0; offset < draw.fetchTemplates.size(); offset += 4)
        for (const std::uint32_t bit : { 1U, 1U << 15, 1U << 31 })
        {
            auto in = draw;
            put(in.fetchTemplates, offset, get(in.fetchTemplates, offset) ^ bit);
            REQUIRE(refusedAs(resolve(in, corpus), "no_corpus_candidate"));
        }
    UNSCOPED_INFO("templates that are missing or short are an incomplete identity");
    auto in = draw;
    in.fetchTemplates.resize(24);
    REQUIRE(refusedAs(resolve(in, corpus), "vertex_metadata_incomplete"));
}

TEST_CASE("corpus_vs_keeps_live_fetch_words_without_a_declaration", "[ctest][native-draw-shader-words]")
{
    const auto       stage = preparedStage("a", originalCode());
    const std::array corpus{ stage };
    const auto       declared = drawInputs(stage, kLayoutA, false);
    const auto       patched  = patchedBy(stage, declared);
    REQUIRE(patched != stage.manifest().code);

    UNSCOPED_INFO("with no declaration bound the guest does not patch and keeps the live fetch words");
    auto bare               = declared;
    bare.declarationAddress = 0;
    bare.vertexCode         = patched;
    const auto kept         = resolve(bare, corpus);
    REQUIRE((kept.ok && kept.match == CorpusVertexMatch::Reconstructed && kept.code == patched));
    REQUIRE((kept.effectiveDigest == IndexedBufferMicrocodeWordDigest(patched) && kept.fetches.size() == 3));
    UNSCOPED_INFO("the controls describe the live words, whose swizzles the patch made");
    REQUIRE((kept.fetches[1].destinationSwizzle == std::array{ FetchComponent::X, FetchComponent::One, FetchComponent::Zero, FetchComponent::One }));
    UNSCOPED_INFO("the same words with a declaration are replayed for it");
    auto bound               = bare;
    bound.declarationAddress = declared.declarationAddress;
    REQUIRE(resolve(bound, corpus).code == patched);
    auto restyled             = bound;
    restyled.declaration      = declarationFor(kLayoutB);
    restyled.arguments.stride = kLayoutB.stride;
    REQUIRE(resolve(restyled, corpus).code != patched);

    UNSCOPED_INFO("unpatched words stay the original words");
    bare.vertexCode     = stage.manifest().code;
    const auto original = resolve(bare, corpus);
    REQUIRE((original.ok && original.match == CorpusVertexMatch::ExactOriginal && original.code == stage.manifest().code));

    UNSCOPED_INFO("linkage still replays, only the fetch sites keep the live words");
    auto       linked         = drawInputs(stage, kLayoutA, true);
    const auto linkedPatched  = patchedBy(stage, linked);
    linked.declarationAddress = 0;
    linked.vertexCode         = linkedPatched;
    const auto linkedKept     = resolve(linked, corpus);
    REQUIRE((linkedKept.ok && linkedKept.code == linkedPatched));
    linked.vertexCode = stage.manifest().code;
    const auto fresh  = resolve(linked, corpus);
    REQUIRE((fresh.ok && slotWord(fresh.code, 8, 0) == 0xC80A8003 && slotWord(fresh.code, 9, 0) == 0xC8000000));
    REQUIRE(std::ranges::equal(std::span(fresh.code).subspan(3 * 12, 12), std::span(stage.manifest().code).subspan(3 * 12, 12)));
}

TEST_CASE("corpus_vs_linkage_sites_accept_only_reachable_forms", "[ctest][native-draw-shader-words]")
{
    const auto       stage = preparedStage("a", originalCode());
    const std::array corpus{ stage };
    const auto       draw = drawInputs(stage, kLayoutA, true);
    const auto       want = patchedBy(stage, draw);

    const auto resolvesWith = [&](std::array<std::uint32_t, 3> first, std::array<std::uint32_t, 3> second)
    {
        auto in       = draw;
        in.vertexCode = stage.manifest().code;
        setSlot(in.vertexCode, 8, first);
        setSlot(in.vertexCode, 9, second);
        const auto resolution = resolve(in, corpus);
        if (resolution.ok)
            return resolution.code == want;
        REQUIRE(refusedAs(resolution, "mutation_outside_patch_site"));
        return false;
    };
    const std::array<std::uint32_t, 3> original8{ 0xC80A8005, 0x0B0B0B01, 0x0C0C0C01 }, original9{ 0xC80C8006, 0x0B0B0B02, 0x0C0C0C02 };
    UNSCOPED_INFO("the original, the original with another nibble, the no-op and the no-op with a nibble");
    REQUIRE(resolvesWith(original8, original9));
    REQUIRE(resolvesWith({ 0xC80A800F, original8[1], original8[2] }, { 0xC80C8000, original9[1], original9[2] }));
    REQUIRE(resolvesWith({ 0xC8000000, 0, 0x02000000 }, { 0xC8000009, 0, 0x02000000 }));
    UNSCOPED_INFO("the original's other bits changed refuse");
    REQUIRE(!resolvesWith({ 0xC80A8005 ^ (1U << 4), original8[1], original8[2] }, original9));
    REQUIRE(!resolvesWith({ 0xC80A8005 ^ (1U << 15), original8[1], original8[2] }, original9));
    REQUIRE(!resolvesWith({ original8[0], original8[1] ^ 1, original8[2] }, original9));
    REQUIRE(!resolvesWith({ original8[0], original8[1], original8[2] ^ 0x100 }, original9));
    UNSCOPED_INFO("another export's words do not stand in for this one");
    REQUIRE(!resolvesWith({ original9[0], original9[1], original9[2] }, original9));
    UNSCOPED_INFO("a no-op with other words or with other high bits refuses");
    REQUIRE(!resolvesWith(original8, { 0xC8000000, 1, 0x02000000 }));
    REQUIRE(!resolvesWith(original8, { 0xC8000000, 0, 0x02000001 }));
    REQUIRE(!resolvesWith(original8, { 0xC8010000, 0, 0x02000000 }));
    REQUIRE(!resolvesWith(original8, { 0xC8008000, 0, 0x02000000 }));
    UNSCOPED_INFO("an instruction unrelated to the export, such as a control-flow or ALU word, refuses");
    REQUIRE(!resolvesWith({ 0x11111111, 0x22222222, 0x33333333 }, original9));
    REQUIRE(!resolvesWith(original8, { 0, 0, 0 }));
}

TEST_CASE("corpus_vs_refuses_mutation_outside_patch_sites", "[ctest][native-draw-shader-words]")
{
    const auto       stage = preparedStage("a", originalCode());
    const std::array corpus{ stage };
    const auto       draw = drawInputs(stage, kLayoutA, true);
    const auto       live = patchedBy(stage, draw);

    const auto refused = [&](Bytes words, const char* reason)
    {
        auto in               = draw;
        in.vertexCode         = std::move(words);
        const auto resolution = resolve(in, corpus);
        UNSCOPED_INFO(reason);
        REQUIRE(refusedAs(resolution, reason));
    };
    auto words = live;
    put(words, 4 * 12, slotWord(words, 4, 0) ^ 1);
    UNSCOPED_INFO("a changed ALU word is outside every patch site");
    refused(words, "mutation_outside_patch_site");
    words = live;
    put(words, 5 * 12 + 8, 0);
    refused(words, "mutation_outside_patch_site");
    words = live;
    put(words, 0, slotWord(words, 0, 0) ^ 0x10);
    UNSCOPED_INFO("a changed control-flow word refuses");
    refused(words, "mutation_outside_patch_site");
    words = live;
    put(words, 10 * 12 + 4, 0);
    refused(words, "mutation_outside_patch_site");

    auto in = draw;
    put(in.vertexMetadata, 2 * 4, 0x00130002);
    UNSCOPED_INFO("a different program word matches no candidate");
    REQUIRE(refusedAs(resolve(in, corpus), "no_corpus_candidate"));
    in = draw;
    in.vertexCode.resize(125);
    REQUIRE(refusedAs(resolve(in, corpus), "vertex_code_size"));
}

TEST_CASE("corpus_vs_refuses_ambiguous_candidates", "[ctest][native-draw-shader-words]")
{
    const auto first = preparedStage("first", originalCode());
    // The second differs from the first only in its UV fetch template.
    const auto       second = preparedStage("second", originalCode(0, 0, 4));
    const std::array corpus{ first, second };
    auto             draw = drawInputs(first, kLayoutA, false);
    draw.vertexCode       = patchedBy(first, draw);

    UNSCOPED_INFO("the live templates select the candidate that owns them");
    const auto chosen = resolve(draw, corpus);
    REQUIRE((chosen.ok && chosen.id == "first" && chosen.candidate == 0));
    auto secondDraw       = drawInputs(second, kLayoutA, false);
    secondDraw.vertexCode = patchedBy(second, secondDraw);
    REQUIRE((resolve(secondDraw, corpus).id == "second"));

    UNSCOPED_INFO("identical words and metadata under two identities refuse");
    const std::array twins{ first, preparedStage("twin", originalCode()) };
    const auto       exact = resolve(drawInputs(first, kLayoutA, false), twins);
    REQUIRE((!exact.ok && exact.error == "ambiguous_candidates" && exact.ambiguous.size() == 2));

    // The linked stage differs from the first only at a linkage site, so the
    // first stage's original words are also the linked stage as the guest linked it.
    auto linkedCode = originalCode();
    setSlot(linkedCode, 8, { 0xC80A8001, 0x0B0B0B01, 0x0C0C0C01 });
    const auto       linked = preparedStage("linked", linkedCode);
    const std::array both{ first, linked };
    const auto       unpatched = drawInputs(first, kLayoutA, true);
    UNSCOPED_INFO("an exact match does not hide a stage that differs only at its sites");
    const auto ambiguous = resolve(unpatched, both);
    REQUIRE((!ambiguous.ok && ambiguous.error == "ambiguous_candidates" && ambiguous.ambiguous == std::vector<std::string>{ "first", "linked" }));
    auto disabled = unpatched;
    for (const auto slot : first.linkageSlots())
        setSlot(disabled.vertexCode, slot, { 0xC8000000, 0, 0x02000000 });
    REQUIRE(refusedAs(resolve(disabled, both), "ambiguous_candidates"));
    UNSCOPED_INFO("a single exact candidate still resolves exact");
    const std::array alone{ first };
    REQUIRE(resolve(unpatched, alone).match == CorpusVertexMatch::ExactOriginal);
}

TEST_CASE("corpus_vs_compares_complete_metadata", "[ctest][native-draw-shader-words]")
{
    const auto code      = originalCode();
    auto       bManifest = makeStage("b", code);
    bManifest.fieldWords = { 0x291 };
    const auto       a = preparedStage("a", code), b = prepare(bManifest);
    const std::array corpus{ a, b };
    const auto       draw = drawInputs(a, kLayoutA, false);

    UNSCOPED_INFO("stages that differ only in a field word are told apart");
    REQUIRE(resolve(draw, corpus).id == "a");
    REQUIRE(resolve(drawInputs(b, kLayoutA, false), corpus).id == "b");
    auto other = draw;
    put(other.vertexMetadata, 9 * 4, 0x292);
    REQUIRE(refusedAs(resolve(other, corpus), "no_corpus_candidate"));

    UNSCOPED_INFO("a different header word beyond the compared ones is still a different stage");
    for (const unsigned index : { 4U, 8U })
    {
        other = draw;
        put(other.vertexMetadata, index * 4, 0x77);
        REQUIRE(refusedAs(resolve(other, corpus), "no_corpus_candidate"));
    }
    UNSCOPED_INFO("an interpolator word and a linkage list word are compared");
    other = draw;
    put(other.vertexMetadata, 13 * 4, 0x00000051);
    REQUIRE(refusedAs(resolve(other, corpus), "no_corpus_candidate"));
    other = draw;
    put(other.vertexMetadata, a.metadata().size() - 4, 0x100A);
    REQUIRE(refusedAs(resolve(other, corpus), "no_corpus_candidate"));

    UNSCOPED_INFO("metadata that stops before a word the guest walks is refused, not matched");
    for (const std::size_t size : { std::size_t(28), std::size_t(36), a.metadata().size() - 4, a.metadata().size() - 8 })
    {
        other = draw;
        other.vertexMetadata.resize(size);
        REQUIRE(refusedAs(resolve(other, corpus), "vertex_metadata_incomplete"));
    }
    UNSCOPED_INFO("so are missing fetch records or templates");
    other = draw;
    other.fetchRecords.clear();
    REQUIRE(refusedAs(resolve(other, corpus), "vertex_metadata_incomplete"));
    other = draw;
    other.fetchTemplates.resize(12);
    REQUIRE(refusedAs(resolve(other, corpus), "vertex_metadata_incomplete"));
}

TEST_CASE("corpus_vs_selects_by_literal_definitions", "[ctest][native-draw-shader-words]")
{
    const auto code       = originalCode();
    auto       bManifest  = makeStage("b", code);
    bManifest.definitions = testDefinitions(0x40000000);
    const auto       a = preparedStage("a", code), b = prepare(bManifest);
    const std::array corpus{ a, b };
    const auto       draw = drawInputs(a, kLayoutA, false);

    UNSCOPED_INFO("same code and metadata, different literals: the draw's definitions pick the stage");
    REQUIRE(resolve(draw, corpus, &a.manifest().definitions).id == "a");
    REQUIRE(resolve(draw, corpus, &b.manifest().definitions).id == "b");
    const auto none = [&](const CorpusVertexDefinitions& definitions)
    {
        return refusedAs(resolve(draw, corpus, &definitions), "no_corpus_candidate");
    };
    auto changed = testDefinitions();
    changed.header[2] ^= 1;
    REQUIRE(none(changed));
    changed                         = testDefinitions();
    changed.floats[0].registerIndex = 5;
    REQUIRE(none(changed));
    changed = testDefinitions();
    changed.int4.push_back({ 2, { 7 }, 0x55 });
    REQUIRE(none(changed));
    changed = testDefinitions();
    changed.trailingWords.push_back(1);
    REQUIRE(none(changed));
    UNSCOPED_INFO("a draw whose container has no table does not match stages that have one");
    REQUIRE(none(CorpusVertexDefinitions{}));
    UNSCOPED_INFO("an unread table refuses");
    REQUIRE(refusedAs(resolve(draw, corpus, nullptr), "vertex_definitions_unread"));
}

TEST_CASE("corpus_vs_int_only_definitions_are_not_no_definitions", "[ctest][native-draw-shader-words]")
{
    const auto code = originalCode();
    // A table with an empty float section and one int4 record, as a draw's
    // reader leaves it, next to a stage whose container has no table at all.
    const std::array<std::uint32_t, 10> words{ 0x10, 0x20, 0x30, 0x40, 20, 0, 0x00020001, 7, 0x55, 0 };
    Bytes                               table(words.size() * 4);
    for (std::size_t i = 0; i < words.size(); ++i)
        put(table, i * 4, words[i]);
    CorpusVertexDefinitions fromTable;
    std::string             error;
    REQUIRE(ParseGuestVertexDefinitions(table, {}, fromTable, error));
    REQUIRE((fromTable.present && fromTable.floats.empty() && fromTable.int4.size() == 1));

    auto noTable        = makeStage("no-table", code);
    noTable.definitions = {};
    auto ints           = makeStage("ints", code);
    ints.definitions    = fromTable;
    const auto       a = prepare(noTable), b = prepare(ints);
    const std::array corpus{ a, b };
    const auto       draw = drawInputs(a, kLayoutA, false);
    UNSCOPED_INFO("the int-only draw selects the stage with the table, not the one without");
    REQUIRE(resolve(draw, corpus, &fromTable).id == "ints");
    const CorpusVertexDefinitions absent;
    REQUIRE(resolve(draw, corpus, &absent).id == "no-table");
    const std::array withoutTable{ a };
    UNSCOPED_INFO("an int-only draw does not fall back to a stage without definitions");
    REQUIRE(refusedAs(resolve(draw, withoutTable, &fromTable), "no_corpus_candidate"));
}

TEST_CASE("corpus_vs_parses_guest_definitions", "[ctest][native-draw-shader-words]")
{
    // 20-byte header (four words and the record size), one float record of four
    // dwords at register 4, one int4 record with one value, and a trailing word.
    const std::array<std::uint32_t, 13> words{ 0x10, 0x20, 0x30, 0x40, 32, 0x00040004, 0x100, 0, 0x00020001, 7, 0x55, 0, 0xAA };
    Bytes                               table(words.size() * 4);
    for (std::size_t i = 0; i < words.size(); ++i)
        put(table, i * 4, words[i]);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> registers;
    for (std::uint32_t k = 0; k < 4; ++k)
        registers.emplace_back(0x4000 + 16 + k, 0x3F800000 + k);

    CorpusVertexDefinitions definitions;
    std::string             error;
    REQUIRE(ParseGuestVertexDefinitions(table, registers, definitions, error));
    CorpusVertexDefinitions want;
    want.present       = true;
    want.header        = { 0x10, 0x20, 0x30, 0x40 };
    want.floats        = { { 4, { 0x3F800000, 0x3F800001, 0x3F800002, 0x3F800003 } } };
    want.int4          = { { 2, { 7 }, 0x55 } };
    want.trailingWords = { 0xAA };
    UNSCOPED_INFO("the physical offset is layout, not identity");
    REQUIRE(definitions == want);

    UNSCOPED_INFO("an empty table is no definitions");
    REQUIRE(ParseGuestVertexDefinitions({}, {}, definitions, error));
    REQUIRE(definitions == CorpusVertexDefinitions{});
    UNSCOPED_INFO("registers that do not follow the table's float records refuse");
    auto wrong = registers;
    wrong[1].first += 4;
    REQUIRE((!ParseGuestVertexDefinitions(table, wrong, definitions, error) && error == "vertex_definitions_malformed" && definitions == CorpusVertexDefinitions{}));
    wrong = registers;
    wrong.pop_back();
    REQUIRE(!ParseGuestVertexDefinitions(table, wrong, definitions, error));
    UNSCOPED_INFO("a table whose size word disagrees with its bytes refuses");
    auto shortTable = table;
    shortTable.resize(table.size() - 4);
    REQUIRE((!ParseGuestVertexDefinitions(shortTable, registers, definitions, error) && error == "vertex_definitions_malformed"));
    auto unterminated = table;
    put(unterminated, 7 * 4, 1);
    REQUIRE(!ParseGuestVertexDefinitions(unterminated, registers, definitions, error));
}

constexpr std::uint32_t kDevice = 0x10000000, kVertexObject = 0x20000000, kCodeBase = 0x00300000, kTableRelative = 0x400, kFloatsAt = 0x00300100;

// Guest memory of a vertex-only or linked draw of `stage` as ReadCorpusVertexIdentity
// finds it: the object pair, the object header, metadata, templates and code. No
// declaration, tables or pixel metadata are present, because the identity read has
// no use for them.
SparseMemory identityMemory(const PreparedCorpusVertexStage& stage, bool pixel)
{
    const auto   draw = drawInputs(stage, kLayoutA, false);
    SparseMemory memory;
    Bytes        objects(8);
    put(objects, 0, pixel ? 0x30000000 : 0);
    put(objects, 4, kVertexObject);
    memory.regions[kDevice + 0x3194] = objects;
    Bytes header(912);
    put(header, 32, kCodeBase);
    put(header, 896, 0x100);
    std::ranges::copy(stage.fetchTemplates(), header.begin() + 68);
    memory.regions[kVertexObject]               = header;
    memory.regions[kVertexObject + 0x100 + 872] = draw.vertexMetadata;
    memory.regions[0x003002C0]                  = draw.vertexCode;
    return memory;
}

// A table with one float record at register 4, one int4 record and a trailing
// word, and the float values it loads.
void addTable(SparseMemory& memory, std::uint32_t floatBits = 0x3F800000)
{
    const std::array<std::uint32_t, 13> words{ 0x10, 0x20, 0x30, 0x40, 32, 0x00040004, kFloatsAt - kCodeBase, 0, 0x00020001, 7, 0x55, 0, 0xAA };
    Bytes                               table(words.size() * 4);
    for (std::size_t i = 0; i < words.size(); ++i)
        put(table, i * 4, words[i]);
    memory.regions[kVertexObject + 872 + kTableRelative] = table;
    Bytes values(16);
    for (std::uint32_t k = 0; k < 4; ++k)
        put(values, k * 4, floatBits + k);
    memory.regions[kFloatsAt] = values;
    auto& header              = memory.regions[kVertexObject];
    put(header, 892, kTableRelative);
}

CorpusVertexDefinitions tableDefinitions(std::uint32_t floatBits = 0x3F800000)
{
    CorpusVertexDefinitions definitions;
    definitions.present       = true;
    definitions.header        = { 0x10, 0x20, 0x30, 0x40 };
    definitions.floats        = { { 4, { floatBits, floatBits + 1, floatBits + 2, floatBits + 3 } } };
    definitions.int4          = { { 2, { 7 }, 0x55 } };
    definitions.trailingWords = { 0xAA };
    return definitions;
}

TEST_CASE("corpus_vs_identity_read_is_complete_without_patching", "[ctest][native-draw-shader-words]")
{
    const auto stage  = preparedStage("a", originalCode());
    const auto draw   = drawInputs(stage, kLayoutA, false);
    auto       memory = identityMemory(stage, false);

    CorpusVertexIdentity identity;
    std::string          error;
    UNSCOPED_INFO("identity read: " + error);
    REQUIRE(ReadCorpusVertexIdentity(kDevice, memory.reader(), identity, error));
    UNSCOPED_INFO("a draw without a pixel shader still reads the interpolator records and every linkage list");
    REQUIRE((identity.vertexMetadata == draw.vertexMetadata && identity.fetchRecords == draw.fetchRecords && identity.fetchTemplates == draw.fetchTemplates));
    UNSCOPED_INFO("the words are the guest's own, unpatched, and a shader with no table has none");
    REQUIRE((identity.vertexCode == stage.manifest().code && identity.definitionsRead && identity.definitions == CorpusVertexDefinitions{}));

    UNSCOPED_INFO("it needs no declaration, tables or pixel metadata in memory, and resolves");
    auto noTable        = makeStage("no-table", originalCode());
    noTable.definitions = {};
    const std::array corpus{ prepare(noTable) };
    const auto       resolution = resolve(draw, identity, corpus);
    REQUIRE((resolution.ok && resolution.id == "no-table"));

    UNSCOPED_INFO("a linked draw reads the same identity");
    auto                 linked = identityMemory(stage, true);
    CorpusVertexIdentity again;
    REQUIRE(ReadCorpusVertexIdentity(kDevice, linked.reader(), again, error));
    REQUIRE((again.vertexMetadata == identity.vertexMetadata && again.vertexCode == identity.vertexCode));
}

TEST_CASE("corpus_vs_identity_read_keeps_table_and_registers_together", "[ctest][native-draw-shader-words]")
{
    const auto stage  = preparedStage("a", originalCode());
    auto       memory = identityMemory(stage, false);
    addTable(memory);
    CorpusVertexIdentity identity;
    std::string          error;
    UNSCOPED_INFO("identity read: " + error);
    REQUIRE(ReadCorpusVertexIdentity(kDevice, memory.reader(), identity, error));
    REQUIRE((identity.definitionsRead && identity.definitions == tableDefinitions()));

    UNSCOPED_INFO("the registers come from the same read as the table, never from an earlier one");
    memory.regions[kFloatsAt][3] = 0x08;
    CorpusVertexIdentity next;
    REQUIRE(ReadCorpusVertexIdentity(kDevice, memory.reader(), next, error));
    auto want                = tableDefinitions();
    want.floats[0].values[0] = 0x3F800008;
    REQUIRE((next.definitions == want && !(next.definitions == identity.definitions)));

    UNSCOPED_INFO("the stage with these literals is told from one with other floats");
    auto matching        = makeStage("matching", originalCode());
    matching.definitions = tableDefinitions();
    auto other           = makeStage("other", originalCode());
    other.definitions    = tableDefinitions(0x40000000);
    const std::array corpus{ prepare(other), prepare(matching) };
    REQUIRE(resolve(drawInputs(corpus[1], kLayoutA, false), identity, corpus).id == "matching");
}

TEST_CASE("corpus_vs_identity_read_is_one_table_snapshot", "[ctest][native-draw-shader-words]")
{
    constexpr std::uint32_t otherFloatsAt = 0x00300200;
    const auto              stage         = preparedStage("a", originalCode());
    auto                    memory        = identityMemory(stage, false);
    addTable(memory);
    Bytes other(16);
    for (std::uint32_t k = 0; k < 4; ++k)
        put(other, k * 4, 0x40000000 + k);
    memory.regions[otherFloatsAt] = other;
    const auto tableAt            = kVertexObject + 872 + kTableRelative;

    // The guest swaps in a different table, with another float record offset and
    // int4 value, right after the reader captured the table.
    auto       base                        = memory.reader();
    bool       swapped                     = false;
    ReadMemory hostile                     = base;
    static_cast<GuestMemoryRead&>(hostile) = [&](std::uint64_t address, std::uint64_t size, bool physical) -> GuestBytes
    {
        auto bytes = base(address, size, physical);
        if (!physical && address == tableAt && size > 20 && !swapped)
        {
            swapped = true;
            put(memory.regions[tableAt], 24, otherFloatsAt - kCodeBase);
            put(memory.regions[tableAt], 36, 8);
        }
        return bytes;
    };
    CorpusVertexIdentity identity;
    std::string          error;
    UNSCOPED_INFO("identity read: " + error);
    REQUIRE(ReadCorpusVertexIdentity(kDevice, hostile, identity, error));
    UNSCOPED_INFO("the float values and the int4 records are those of the first table, not a mix");
    REQUIRE(swapped);
    REQUIRE((identity.definitionsRead && identity.definitions == tableDefinitions()));
    UNSCOPED_INFO("a later read sees the swapped table");
    CorpusVertexIdentity later;
    REQUIRE(ReadCorpusVertexIdentity(kDevice, base, later, error));
    auto want              = tableDefinitions(0x40000000);
    want.int4[0].values[0] = 8;
    REQUIRE(later.definitions == want);
}

TEST_CASE("corpus_vs_identity_read_keeps_int_only_tables", "[ctest][native-draw-shader-words]")
{
    const auto stage  = preparedStage("a", originalCode());
    auto       memory = identityMemory(stage, false);
    // One int4 record and no float records: no registers load, but the table is there.
    const std::array<std::uint32_t, 10> words{ 0x10, 0x20, 0x30, 0x40, 20, 0, 0x00020001, 7, 0x55, 0 };
    Bytes                               table(words.size() * 4);
    for (std::size_t i = 0; i < words.size(); ++i)
        put(table, i * 4, words[i]);
    memory.regions[kVertexObject + 872 + kTableRelative] = table;
    put(memory.regions[kVertexObject], 892, kTableRelative);

    CorpusVertexIdentity identity;
    std::string          error;
    UNSCOPED_INFO("identity read: " + error);
    REQUIRE(ReadCorpusVertexIdentity(kDevice, memory.reader(), identity, error));
    REQUIRE((identity.definitionsRead && identity.definitions.present && identity.definitions.floats.empty() && identity.definitions.int4.size() == 1));
    UNSCOPED_INFO("a stage whose container has no table is not this draw's stage");
    auto noTable        = makeStage("no-table", originalCode());
    noTable.definitions = {};
    const std::array corpus{ prepare(noTable) };
    REQUIRE(refusedAs(resolve(drawInputs(stage, kLayoutA, false), identity, corpus), "no_corpus_candidate"));
}

TEST_CASE("corpus_vs_identity_read_refuses_what_it_cannot_read_whole", "[ctest][native-draw-shader-words]")
{
    const auto stage = preparedStage("a", originalCode());
    auto       good  = identityMemory(stage, false);
    addTable(good);
    CorpusVertexIdentity identity;
    std::string          error;
    REQUIRE(ReadCorpusVertexIdentity(kDevice, good.reader(), identity, error));

    const auto refuses = [&](const SparseMemory& memory, const char* reason)
    {
        identity.definitionsRead = true;
        const bool ok            = ReadCorpusVertexIdentity(kDevice, memory.reader(), identity, error);
        UNSCOPED_INFO(reason);
        return !ok && error == reason && !identity.definitionsRead && identity.vertexCode.empty() && identity.vertexMetadata.empty();
    };
    const auto tableAt = kVertexObject + 872 + kTableRelative;

    auto bad = good;
    put(bad.regions[tableAt], 16, 8192);
    UNSCOPED_INFO("a table larger than the loader accepts");
    REQUIRE(refuses(bad, "corpus_identity_literals"));
    bad = good;
    put(bad.regions[tableAt], 16, 30);
    UNSCOPED_INFO("a table whose size is not whole dwords");
    REQUIRE(refuses(bad, "corpus_identity_literals"));
    bad = good;
    bad.regions[tableAt].resize(good.regions.at(tableAt).size() - 4);
    UNSCOPED_INFO("a table cut short");
    REQUIRE(refuses(bad, "corpus_identity_unreadable"));
    bad = good;
    bad.regions.erase(kFloatsAt);
    UNSCOPED_INFO("float values that cannot be read");
    REQUIRE(refuses(bad, "corpus_identity_literals"));

    bad = good;
    bad.regions[kVertexObject + 0x100 + 872].resize(good.regions.at(kVertexObject + 0x100 + 872).size() - 4);
    UNSCOPED_INFO("a linkage list cut before its terminator");
    REQUIRE(refuses(bad, "corpus_identity_unreadable"));
    bad = good;
    bad.regions.erase(0x003002C0);
    UNSCOPED_INFO("unreadable microcode");
    REQUIRE(refuses(bad, "corpus_identity_unreadable"));
    bad = good;
    put(bad.regions[kVertexObject], 68, 0);
    bad.regions[kVertexObject].resize(70);
    UNSCOPED_INFO("an object header cut short");
    REQUIRE(refuses(bad, "corpus_identity_unreadable"));
    bad = good;
    put(bad.regions[kDevice + 0x3194], 4, 0);
    UNSCOPED_INFO("no vertex shader bound");
    REQUIRE(refuses(bad, "corpus_identity_vertex_unset"));

    bad = good;
    put(bad.regions[kVertexObject + 0x100 + 872], 4, 0x20000);
    UNSCOPED_INFO("microcode larger than any stage");
    REQUIRE(refuses(bad, "corpus_identity_code_extent"));
    bad = good;
    put(bad.regions[kVertexObject + 0x100 + 872], 28, 33);
    UNSCOPED_INFO("more fetch records than the patch models");
    REQUIRE(refuses(bad, "corpus_identity_metadata_extent"));

    UNSCOPED_INFO("a vertex-only draw of variant 1 keeps its templates elsewhere, which the patch does not model");
    bad = good;
    put(bad.regions[kVertexObject], 872, 0x20);
    REQUIRE(refuses(bad, "corpus_identity_variant_unsupported"));
    bad = identityMemory(stage, true);
    put(bad.regions[kVertexObject], 872, 0x20);
    REQUIRE(ReadCorpusVertexIdentity(kDevice, bad.reader(), identity, error));
}

struct IdentityResult
{
    bool                 ok = false;
    std::string          error;
    CorpusVertexIdentity identity;
    unsigned             reads = 0;
};

// With a view the read may be served by this thread's memo; without one it always
// reads.
IdentityResult readIdentity(const SparseMemory& memory, bool withView)
{
    IdentityResult result;
    memory.reads = 0;
    result.ok    = ReadCorpusVertexIdentity(kDevice, withView ? memory.viewed() : memory.reader(), result.identity, result.error);
    result.reads = memory.reads;
    return result;
}

bool sameIdentity(const CorpusVertexIdentity& a, const CorpusVertexIdentity& b)
{
    return a.vertexCode == b.vertexCode && a.vertexMetadata == b.vertexMetadata && a.fetchRecords == b.fetchRecords && a.fetchTemplates == b.fetchTemplates && a.definitions == b.definitions && a.definitionsRead == b.definitionsRead;
}

TEST_CASE("corpus_vs_identity_memo_serves_only_unchanged_reads", "[ctest][native-draw-shader-words]")
{
    const auto stage  = preparedStage("a", originalCode());
    auto       memory = identityMemory(stage, false);
    addTable(memory);
    const auto tableAt = kVertexObject + 872 + kTableRelative;

    const auto first = readIdentity(memory, true);
    UNSCOPED_INFO("identity read: " + first.error);
    REQUIRE((first.ok && first.reads > 1));
    UNSCOPED_INFO("the memo answers the same identity as a read without one");
    const auto plain = readIdentity(memory, false);
    REQUIRE((plain.ok && sameIdentity(first.identity, plain.identity)));

    UNSCOPED_INFO("an unchanged object costs only the object pair read");
    const auto again = readIdentity(memory, true);
    REQUIRE((again.ok && again.reads == 1 && sameIdentity(again.identity, first.identity)));
    UNSCOPED_INFO("a caller with no view always reads");
    REQUIRE(readIdentity(memory, false).reads == plain.reads);

    // Every change is read again and gives what a read without the memo gives.
    const auto changes = [&](const char* what, const std::function<void(SparseMemory&)>& change, bool differs)
    {
        readIdentity(memory, true);
        auto changed = memory;
        change(changed);
        const auto got  = readIdentity(changed, true);
        const auto want = readIdentity(changed, false);
        UNSCOPED_INFO(std::string(what) + ": " + got.error + " | " + want.error);
        REQUIRE((got.ok == want.ok && got.error == want.error && sameIdentity(got.identity, want.identity)));
        REQUIRE(got.reads > 1);
        UNSCOPED_INFO(std::string(what) + ": the change is visible in the result");
        REQUIRE((got.ok != first.ok || got.error != first.error || !sameIdentity(got.identity, first.identity)) == differs);
    };
    changes("code byte at the start", [](SparseMemory& m)
            {
                m.regions[0x003002C0][0] ^= 1;
            },
            true);
    changes("code byte at the end", [](SparseMemory& m)
            {
                m.regions[0x003002C0].back() ^= 1;
            },
            true);
    changes("metadata word", [](SparseMemory& m)
            {
                m.regions[kVertexObject + 0x100 + 872][9] ^= 1;
            },
            true);
    changes("fetch template", [](SparseMemory& m)
            {
                m.regions[kVertexObject][70] ^= 1;
            },
            true);
    changes("definition table int4 value", [&](SparseMemory& m)
            {
                put(m.regions[tableAt], 36, 8);
            },
            true);
    changes("definition table trailing word", [&](SparseMemory& m)
            {
                put(m.regions[tableAt], 48, 0xBB);
            },
            true);
    changes("float literal value", [](SparseMemory& m)
            {
                m.regions[kFloatsAt][3] = 0x08;
            },
            true);
    changes("table cut short", [&](SparseMemory& m)
            {
                m.regions[tableAt].resize(m.regions[tableAt].size() - 4);
            },
            true);
    changes("float values unmapped", [](SparseMemory& m)
            {
                m.regions.erase(kFloatsAt);
            },
            true);
    changes("code address moved", [](SparseMemory& m)
            {
                put(m.regions[kVertexObject], 32, kCodeBase + 0x10);
            },
            true);
    changes("no table linked", [](SparseMemory& m)
            {
                put(m.regions[kVertexObject], 892, 0);
            },
            true);
    changes("a header byte the identity does not carry but the read covers", [](SparseMemory& m)
            {
                m.regions[kVertexObject][500] ^= 1;
            },
            false);
}

TEST_CASE("corpus_vs_identity_memo_is_per_vertex_object", "[ctest][native-draw-shader-words]")
{
    const auto              stage  = preparedStage("a", originalCode());
    auto                    memory = identityMemory(stage, false);
    constexpr std::uint32_t kOther = kVertexObject + 0x10000;
    // A second object whose words differ, bound after the first was read.
    auto other                          = memory;
    other.regions[kOther]               = memory.regions.at(kVertexObject);
    other.regions[kOther + 0x100 + 872] = memory.regions.at(kVertexObject + 0x100 + 872);
    other.regions[kOther][70] ^= 1;
    put(other.regions.at(kDevice + 0x3194), 4, kOther);
    const auto first = readIdentity(memory, true);
    REQUIRE(first.ok);
    const auto second = readIdentity(other, true);
    const auto plain  = readIdentity(other, false);
    UNSCOPED_INFO("the other object is read, not answered from the first: " + second.error);
    REQUIRE((second.ok && plain.ok && sameIdentity(second.identity, plain.identity) && !sameIdentity(second.identity, first.identity) && second.reads > 1));
    // A refusal after the object was stored: the changed read fails, again and
    // again, never answered by the stored entry, and the entry still serves its own words.
    UNSCOPED_INFO("a refusal is read again and never kept");
    {
        auto withTable = identityMemory(stage, false);
        addTable(withTable);
        REQUIRE(readIdentity(withTable, true).ok);
        auto cut = withTable;
        cut.regions.erase(kFloatsAt);
        const auto refusedFirst  = readIdentity(cut, true);
        const auto refusedSecond = readIdentity(cut, true);
        UNSCOPED_INFO("the unmapped float values refuse: " + refusedFirst.error + " | " + refusedSecond.error);
        REQUIRE((!refusedFirst.ok && !refusedSecond.ok && refusedFirst.error == refusedSecond.error && refusedFirst.reads > 1 && refusedSecond.reads > 1));
        UNSCOPED_INFO("the stored words still answer the unchanged object");
        const auto afterwards = readIdentity(withTable, true);
        REQUIRE((afterwards.ok && afterwards.reads == 1));
    }
    put(other.regions.at(kDevice + 0x3194), 4, 0);
    const auto unset = readIdentity(other, true);
    REQUIRE((!unset.ok && unset.error == "corpus_identity_vertex_unset"));
    UNSCOPED_INFO("a pixel shader bound or not is part of the read: variant 1 refuses only without one");
    auto linkedMemory = identityMemory(stage, true);
    put(linkedMemory.regions[kVertexObject], 872, 0x20);
    REQUIRE(readIdentity(linkedMemory, true).ok);
    put(linkedMemory.regions.at(kDevice + 0x3194), 0, 0);
    const auto vertexOnly = readIdentity(linkedMemory, true);
    REQUIRE((!vertexOnly.ok && vertexOnly.error == "corpus_identity_variant_unsupported"));
    UNSCOPED_INFO("a pending resolve over the words, which the view will not show, is read through");
    SparseMemory hidden = memory;
    // The object is stored with this memory, so the empty view is the only reason to read through.
    REQUIRE(readIdentity(hidden, true).ok);
    REQUIRE(readIdentity(hidden, true).reads == 1);
    ReadMemory blind = hidden.viewed();
    blind.view       = [](std::uint64_t, std::uint64_t, bool) -> std::span<const std::uint8_t>
    {
        return {};
    };
    CorpusVertexIdentity viaBlind;
    std::string          error;
    hidden.reads = 0;
    REQUIRE(ReadCorpusVertexIdentity(kDevice, blind, viaBlind, error));
    REQUIRE((hidden.reads > 1 && sameIdentity(viaBlind, first.identity)));
}

// The vertex object may start at the object pair itself or right after it; its
// header is read like any other bytes, so a change to it is seen either way.
TEST_CASE("corpus_vs_identity_memo_covers_a_header_beside_the_object_pair", "[ctest][native-draw-shader-words]")
{
    const auto stage = preparedStage("a", originalCode());
    for (const std::uint32_t skip : { 0U, 8U })
    {
        auto                memory   = identityMemory(stage, false);
        const std::uint32_t at       = kDevice + 0x3194 + skip;
        auto                header   = memory.regions.at(kVertexObject);
        const auto          metadata = memory.regions.at(kVertexObject + 0x100 + 872);
        memory.regions.erase(kVertexObject);
        memory.regions.erase(kVertexObject + 0x100 + 872);
        memory.regions[at + 0x100 + 872] = metadata;
        if (skip == 0)
        {
            // One region holds the pair, which is the header's first two words.
            put(header, 0, 0);
            put(header, 4, at);
            memory.regions[at] = header;
        }
        else
        {
            put(memory.regions.at(kDevice + 0x3194), 4, at);
            memory.regions[at] = header;
        }
        const auto first = readIdentity(memory, true);
        UNSCOPED_INFO("the identity reads with the header at the pair + " + std::to_string(skip) + ": " + first.error);
        REQUIRE(first.ok);
        const auto again = readIdentity(memory, true);
        REQUIRE((again.ok && again.reads == 1 && sameIdentity(again.identity, first.identity)));
        auto variant = memory;
        put(variant.regions.at(at), 872, 0x20);
        const auto got  = readIdentity(variant, true);
        const auto want = readIdentity(variant, false);
        UNSCOPED_INFO("a header word changed after a stored read is seen with the header at the pair + " + std::to_string(skip) + ": " + got.error);
        REQUIRE((!got.ok && got.error == "corpus_identity_variant_unsupported" && got.error == want.error && got.reads > 1));
    }
}

TEST_CASE("corpus_vs_identity_memo_holds_few_objects_and_keeps_them_apart", "[ctest][native-draw-shader-words]")
{
    const auto stage  = preparedStage("a", originalCode());
    auto       memory = identityMemory(stage, false);
    const auto header = memory.regions.at(kVertexObject);
    const auto linked = memory.regions.at(kVertexObject + 0x100 + 872);
    // More objects than the memo has slots, each with templates of its own, read
    // twice over: every read is the uncached result, so a slot is never answered
    // with another object's identity, and an evicted object is read again.
    constexpr unsigned kObjects = 700;
    for (unsigned i = 0; i < kObjects; ++i)
    {
        const std::uint32_t at           = 0x21000000 + i * 0x2000;
        memory.regions[at]               = header;
        memory.regions[at][70]           = static_cast<std::uint8_t>(i);
        memory.regions[at][71]           = static_cast<std::uint8_t>(i >> 8);
        memory.regions[at + 0x100 + 872] = linked;
    }
    std::set<Bytes> seen;
    for (unsigned round = 0; round < 2; ++round)
        for (unsigned i = 0; i < kObjects; ++i)
        {
            put(memory.regions.at(kDevice + 0x3194), 4, 0x21000000 + i * 0x2000);
            const auto got  = readIdentity(memory, true);
            const auto want = readIdentity(memory, false);
            if (!(got.ok && want.ok && sameIdentity(got.identity, want.identity)))
            {
                UNSCOPED_INFO("object " + std::to_string(i) + " round " + std::to_string(round) + ": " + got.error);
                REQUIRE(false);
            }
            seen.insert(got.identity.fetchTemplates);
        }
    UNSCOPED_INFO("every object gave its own identity");
    REQUIRE(seen.size() == kObjects);
}

TEST_CASE("corpus_vs_fetch_controls_after_sort_and_coalesce", "[ctest][native-draw-shader-words]")
{
    const auto       stage = preparedStage("a", originalCode(0x80000000, 0x80000000));
    const std::array corpus{ stage };
    const auto       prefetchCount = [](const CorpusVertexResolution& resolution, unsigned slot)
    {
        return (slotWord(resolution.code, slot, 0) >> 27) & 7;
    };
    const std::array keep{ FetchComponent::X, FetchComponent::Y, FetchComponent::Z, FetchComponent::Keep };
    const std::array uv{ FetchComponent::X, FetchComponent::One, FetchComponent::Zero, FetchComponent::One };

    // Layout A: the UV (dwords 4..5) and color (dword 6) fetches stay in record
    // order and merge: the color is a mini fetch and the UV prefetches the span.
    const auto unsorted = resolve(drawInputs(stage, kLayoutA, false), corpus);
    REQUIRE(unsorted.fetches.size() == 3);
    UNSCOPED_INFO("the position fetch is outside the group");
    REQUIRE((!unsorted.fetches[0].mini && prefetchCount(unsorted, 3) == 0));
    REQUIRE((unsorted.fetches[1].sourceRecord == 1 && unsorted.fetches[1].destinationSwizzle == uv && !unsorted.fetches[1].mini));
    REQUIRE((unsorted.fetches[2].sourceRecord == 2 && unsorted.fetches[2].destinationSwizzle == keep && unsorted.fetches[2].mini));
    UNSCOPED_INFO("span = color size 1 - UV offset 4 + color offset 6 = 3, so prefetch count 2");
    REQUIRE(prefetchCount(unsorted, 6) == 2);

    // Layout B: the color precedes the UV, so the sort swaps them before merging.
    const auto sorted = resolve(drawInputs(stage, kLayoutB, false), corpus);
    UNSCOPED_INFO("swizzles and the mini flag follow the instruction to its new slot");
    REQUIRE((sorted.fetches[1].slot == 6 && sorted.fetches[1].sourceRecord == 2 && sorted.fetches[1].destinationSwizzle == keep && !sorted.fetches[1].mini));
    REQUIRE((sorted.fetches[2].slot == 7 && sorted.fetches[2].sourceRecord == 1 && sorted.fetches[2].destinationSwizzle == uv && sorted.fetches[2].mini));
    UNSCOPED_INFO("span = UV size 2 - color offset 4 + UV offset 6 = 4, so prefetch count 3");
    REQUIRE(prefetchCount(sorted, 6) == 3);
    REQUIRE((slotWord(sorted.code, 6, 1) & 0xFFF) == 0xE88);
    REQUIRE((slotWord(sorted.code, 7, 1) & 0xFFF) == 0xB28);
    REQUIRE(((slotWord(sorted.code, 7, 1) >> 30) & 1) == 1);
}

TEST_CASE("corpus_vs_prepared_stages_are_immutable", "[ctest][native-draw-shader-words]")
{
    static_assert(std::is_same_v<decltype(std::declval<const PreparedCorpusVertexStage&>().manifest()), const CorpusVertexStage&>);
    static_assert(std::is_same_v<decltype(std::declval<const PreparedCorpusVertexStage&>().metadata()), std::span<const std::uint8_t>>);
    static_assert(std::is_same_v<decltype(std::declval<const PreparedCorpusVertexStage&>().siteKinds()), std::span<const std::uint8_t>>);

    auto       manifest = makeStage("a", originalCode());
    const auto stage    = prepare(manifest);
    const auto draw     = drawInputs(stage, kLayoutA, true);
    const auto want     = patchedBy(stage, draw);
    UNSCOPED_INFO("editing the manifest after preparing leaves the prepared stage as it was");
    manifest.header[2] = 0x07000000;
    manifest.code[4 * 12] ^= 1;
    manifest.fetchRecords.clear();
    manifest.definitions = {};
    const std::array corpus{ stage };
    const auto       resolution = resolve(draw, corpus);
    REQUIRE((resolution.ok && resolution.code == want));
    UNSCOPED_INFO("linkage still replays: the used export took the PS register");
    REQUIRE(slotWord(resolution.code, 8, 0) == 0xC80A8003);
}

TEST_CASE("corpus_vs_stage_and_control_refusals", "[ctest][native-draw-shader-words]")
{
    std::string               error;
    PreparedCorpusVertexStage prepared;
    const auto                refusedStage = [&](const CorpusVertexStage& manifest, const char* reason)
    {
        UNSCOPED_INFO(reason);
        return !PrepareCorpusVertexStage(manifest, prepared, error) && error == reason && !prepared.prepared() && prepared.manifest().code.empty();
    };
    auto stage       = makeStage("a", originalCode());
    stage.wordDigest = "00";
    UNSCOPED_INFO("a manifest digest that is not the code's digest");
    REQUIRE(refusedStage(stage, "corpus_stage_digest"));
    stage                 = makeStage("a", originalCode());
    stage.linkageLists[0] = { 0x1003 };
    UNSCOPED_INFO("a linkage site on a fetch slot");
    REQUIRE(refusedStage(stage, "corpus_stage_patch_sites_overlap"));
    stage                 = makeStage("a", originalCode());
    stage.fetchRecords[1] = 0x00105020;
    REQUIRE(refusedStage(stage, "corpus_stage_fetch_slot"));
    stage                  = makeStage("a", originalCode());
    stage.interpolators[1] = 0x000002B0;
    UNSCOPED_INFO("two lists that disagree where they share storage");
    REQUIRE(refusedStage(stage, "corpus_stage_linkage_lists"));

    UNSCOPED_INFO("a fetch record on a slot that is not a vertex fetch");
    stage                 = makeStage("a", originalCode());
    stage.fetchRecords[1] = 0x00104004;
    REQUIRE(refusedStage(stage, "corpus_stage_fetch_site_kind"));
    stage                 = makeStage("a", originalCode());
    stage.fetchRecords[1] = 0x00104001;
    UNSCOPED_INFO("a fetch record on a control-flow slot");
    REQUIRE(refusedStage(stage, "corpus_stage_fetch_site_kind"));
    stage = makeStage("a", originalCode());
    UNSCOPED_INFO("a fetch record on a slot outside every exec clause");
    {
        auto code = originalCode();
        setPair(code, 1, exec(6, 1, 1), exec(8, 3, 0));
        auto outside = makeStage("a", code);
        REQUIRE(refusedStage(outside, "corpus_stage_fetch_site_kind"));
    }
    UNSCOPED_INFO("a fetch record on a texture fetch");
    {
        auto code = originalCode();
        put(code, 3 * 12, slotWord(code, 3, 0) | 1U);
        REQUIRE(refusedStage(makeStage("a", code), "corpus_stage_fetch_site_kind"));
    }
    UNSCOPED_INFO("a linkage site on a control-flow slot would hide changed control flow");
    stage                 = makeStage("a", originalCode());
    stage.linkageLists[0] = { 0x1001 };
    REQUIRE(refusedStage(stage, "corpus_stage_linkage_site_kind"));
    UNSCOPED_INFO("a linkage site on an ALU instruction that is not an export");
    stage                 = makeStage("a", originalCode());
    stage.linkageLists[0] = { 0x1004 };
    REQUIRE(refusedStage(stage, "corpus_stage_linkage_site_kind"));
    UNSCOPED_INFO("a linkage site outside every exec clause");
    {
        auto code = originalCode();
        setPair(code, 1, exec(6, 2, 5), exec(8, 1, 0));
        REQUIRE(refusedStage(makeStage("a", code), "corpus_stage_linkage_site_kind"));
    }
    UNSCOPED_INFO("an exec clause that runs past the code");
    {
        auto code = originalCode();
        setPair(code, 1, exec(6, 2, 5), exec(10, 3, 0));
        REQUIRE(refusedStage(makeStage("a", code), "corpus_stage_exec_clause"));
    }

    UNSCOPED_INFO("a default stage is unprepared and refused");
    const PreparedCorpusVertexStage unprepared;
    const auto                      known = preparedStage("a", originalCode());
    const std::array                unpreparedCorpus{ unprepared };
    REQUIRE(refusedAs(resolve(drawInputs(known, kLayoutA, false), unpreparedCorpus), "corpus_stage_unprepared"));

    const auto refusal = [](const PreparedCorpusVertexStage& candidate, const SolidDrawInputs& draw)
    {
        const std::array corpus{ candidate };
        return resolve(draw, corpus).error;
    };
    const auto relative = preparedStage("a", []
                                        {
                                            auto code = originalCode();
                                            setSlot(code, 3, fetchTemplate(1, kXyzw));
                                            put(code, 3 * 12, slotWord(code, 3, 0) | (1U << 18));
                                            return code;
                                        }());
    UNSCOPED_INFO("a relative destination register has no modeled control");
    REQUIRE(refusal(relative, drawInputs(relative, kLayoutA, false)) == "fetch_destination_relative");
}
