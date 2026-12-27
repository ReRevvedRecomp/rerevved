#include "gpu/guest_d3d/solid_draw_adapter.h"
#include "gpu/guest_d3d/vertex_fetch_replay.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

using namespace rerevved::gpu::guest_d3d;

namespace
{

using Bytes = std::vector<std::uint8_t>;

void put(Bytes& bytes, std::size_t offset, std::uint32_t value)
{
    for (unsigned c = 0; c < 4; ++c)
        bytes[offset + c] = static_cast<std::uint8_t>(value >> (24 - c * 8));
}

std::uint32_t get(const Bytes& bytes, std::size_t offset)
{
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

// The title's fetch patch tables at 0x82091394 and 0x820913A8 as a capture holds
// them; the format table here sizes three synthetic format codes.
Bytes swizzleTable()
{
    constexpr std::array<std::uint16_t, 8> table{ 0xE000, 0x1C00, 0x0380, 0x0070, 0x0008, 0x000A, 0x0008, 0x000E };
    Bytes                                  bytes(16);
    for (unsigned i = 0; i < 8; ++i)
    {
        bytes[i * 2]     = static_cast<std::uint8_t>(table[i] >> 8);
        bytes[i * 2 + 1] = static_cast<std::uint8_t>(table[i]);
    }
    return bytes;
}

Bytes formatTable()
{
    Bytes bytes(64);
    bytes[22] = 3;
    bytes[5]  = 2;
    bytes[9]  = 1;
    return bytes;
}

struct Element
{
    std::uint32_t stream, offset, type, usage, usageIndex;
};

Bytes declarationOf(const std::vector<Element>& elements)
{
    Bytes declaration(elements.size() * 12);
    for (std::size_t i = 0; i < elements.size(); ++i)
    {
        put(declaration, i * 12, elements[i].stream << 16 | elements[i].offset);
        put(declaration, i * 12 + 4, elements[i].type);
        declaration[i * 12 + 9]  = static_cast<std::uint8_t>(elements[i].usage);
        declaration[i * 12 + 10] = static_cast<std::uint8_t>(elements[i].usageIndex);
    }
    return declaration;
}

Bytes wordsOf(std::initializer_list<std::uint32_t> values)
{
    Bytes       bytes(values.size() * 4);
    std::size_t at = 0;
    for (const auto value : values)
        put(bytes, at++ * 4, value);
    return bytes;
}

// A position, a UV and a color element, in the two orders the group sort tells apart.
constexpr std::uint32_t kPositionType = 0x00130456, kUvType = 0x002C0445, kColorType = 0x003A2009;

Bytes layoutA()
{
    return declarationOf({ { 0, 0, kPositionType, 0, 0 }, { 0, 16, kUvType, 4, 0 }, { 0, 24, kColorType, 11, 0 } });
}

Bytes layoutB()
{
    return declarationOf({ { 0, 0, kPositionType, 0, 0 }, { 0, 24, kUvType, 4, 0 }, { 0, 16, kColorType, 11, 0 } });
}

// Templates as the shader's vertex fetch slots hold them: opcode bit, destination
// register and swizzle in word 0 and 1.
Bytes templatesOf(std::initializer_list<std::array<std::uint32_t, 3>> fetches)
{
    Bytes bytes;
    for (const auto& fetch : fetches)
    {
        bytes.resize(bytes.size() + 12);
        for (unsigned lane = 0; lane < 3; ++lane)
            put(bytes, bytes.size() - 12 + lane * 4, fetch[lane]);
    }
    return bytes;
}

Bytes standardTemplates()
{
    return templatesOf({ { (1U << 19) | (1U << 12), 0x688, 0 }, { (1U << 19) | (2U << 12), 0x6A8, 0 }, { (1U << 19) | (3U << 12), 0x688, 0 } });
}

Bytes patternCode(unsigned slots)
{
    Bytes code(slots * 12);
    for (std::size_t i = 0; i < code.size(); ++i)
        code[i] = static_cast<std::uint8_t>(0x40 + i * 7);
    return code;
}

VertexFetchReplayInputs inputsOf(Bytes records, Bytes templates, Bytes declaration, std::uint8_t stride = 7, std::uint32_t codeSlots = 11)
{
    VertexFetchReplayInputs in;
    in.records          = std::move(records);
    in.templates        = std::move(templates);
    in.declaration      = std::move(declaration);
    in.streamStrides    = Bytes(16, 0);
    in.streamStrides[0] = stride;
    in.swizzleTable     = swizzleTable();
    in.formatTable      = formatTable();
    in.codeSlots        = codeSlots;
    return in;
}

// The existing solid-draw patch of the same inputs, variant zero, stream zero.
bool referencePatch(const VertexFetchReplayInputs& in, const Bytes& code, std::uint32_t stride, Bytes& patched, std::vector<PatchedFetchSite>& sites, std::string& error)
{
    SolidDrawInputs draw;
    draw.vertexMetadata.assign(32, 0);
    put(draw.vertexMetadata, 28, static_cast<std::uint32_t>(in.records.size() / 4));
    draw.fetchRecords   = in.records;
    draw.fetchTemplates = in.templates;
    draw.declaration    = in.declaration;
    draw.swizzleTable   = in.swizzleTable;
    draw.formatTable    = in.formatTable;
    // Offsets 0..60 cover every declaration here; admission is not the topic.
    std::vector<std::uint32_t> admitted;
    for (std::uint32_t offset = 0; offset < stride; offset += 4)
        admitted.push_back(offset);
    return PatchVertexFetch(draw, code, admitted, patched, error, stride, &sites);
}

// Stores each write into microcode that starts at the code destination. False, with `code` unchanged, when a
// slot exceeds 0xFFF or a write lies outside it.
bool ApplyVertexFetchReplay(const VertexFetchReplayPlan& plan, std::span<std::uint8_t> code)
{
    if (!plan.ok)
        return false;
    // The guest's slot is 12 bits; offsets are 64-bit so no plan can wrap them.
    for (const auto& write : plan.writes)
        if (write.slot > 0xFFF || std::uint64_t(write.slot) * 12 + 12 > code.size())
            return false;
    for (const auto& write : plan.writes)
        for (unsigned lane = 0; lane < 3; ++lane)
            for (unsigned c = 0; c < 4; ++c)
                code[static_cast<std::size_t>(std::uint64_t(write.slot) * 12 + lane * 4 + c)] = static_cast<std::uint8_t>(write.words[lane] >> (24 - c * 8));
    return true;
}

bool replayed(const VertexFetchReplayInputs& in, const Bytes& code, Bytes& out, VertexFetchReplayPlan& plan)
{
    plan = PlanVertexFetchReplay(in);
    out  = code;
    return plan.ok && ApplyVertexFetchReplay(plan, out);
}

void requireMatchesPatch(const VertexFetchReplayInputs& in, const Bytes& code)
{
    Bytes                         patched, applied;
    std::vector<PatchedFetchSite> sites;
    std::string                   error;
    VertexFetchReplayPlan         plan;
    REQUIRE(referencePatch(in, code, in.streamStrides[0] * 4U, patched, sites, error));
    REQUIRE(replayed(in, code, applied, plan));
    UNSCOPED_INFO("the replayed microcode is the existing patch's, byte for byte");
    REQUIRE(applied == patched);
    UNSCOPED_INFO("one write per record, naming the existing patch's slot, source record and element");
    REQUIRE(plan.writes.size() == sites.size());
    for (std::size_t i = 0; i < sites.size(); ++i)
        REQUIRE((plan.writes[i].slot == sites[i].slot && plan.writes[i].sourceRecord == sites[i].sourceRecord && plan.writes[i].declarationElement == sites[i].declarationElement));
    UNSCOPED_INFO("bytes outside the written slots stay as they were");
    for (unsigned slot = 0; slot < code.size() / 12; ++slot)
    {
        const bool written = std::ranges::any_of(plan.writes, [&](const auto& write)
                                                 {
                                                     return write.slot == slot;
                                                 });
        REQUIRE((written || std::equal(code.begin() + slot * 12, code.begin() + slot * 12 + 12, applied.begin() + slot * 12)));
    }
}

const VertexFetchReplayWrite& writeOf(const VertexFetchReplayPlan& plan, std::uint32_t sourceRecord)
{
    const auto found = std::ranges::find_if(plan.writes, [&](const auto& write)
                                            {
                                                return write.sourceRecord == sourceRecord;
                                            });
    REQUIRE(found != plan.writes.end());
    return *found;
}

} // namespace

TEST_CASE("vertex_fetch_replay_matches_patch", "[ctest][vertex-fetch-replay]")
{
    const auto code = patternCode(11);
    UNSCOPED_INFO("declared order: the group is already sorted");
    requireMatchesPatch(inputsOf(wordsOf({ 0x3, 0x00104006, 0x0010B007 }), standardTemplates(), layoutA()), code);
    UNSCOPED_INFO("color before UV: the flagged group sorts by declared offset");
    requireMatchesPatch(inputsOf(wordsOf({ 0x3, 0x00104006, 0x0010B007 }), standardTemplates(), layoutB()), code);
    UNSCOPED_INFO("a closing record with both flag bits stays out of the sort");
    requireMatchesPatch(inputsOf(wordsOf({ 0x3, 0x00104006, 0x0030B007 }), standardTemplates(), layoutB()), code);
    UNSCOPED_INFO("a semantic without an element fetches the k_8_8_8_8 default");
    {
        const auto in = inputsOf(wordsOf({ 0x3, 0x00106006, 0x0010B007 }), standardTemplates(), layoutA(), 9);
        requireMatchesPatch(in, code);
        const auto  plan = PlanVertexFetchReplay(in);
        const auto& miss = writeOf(plan, 1);
        REQUIRE((plan.ok && miss.declarationElement == kNoDeclarationElement && (miss.words[0] >> 20 & 0x7F) == 95 && (miss.words[2] & 0xFF) == 9));
    }
    UNSCOPED_INFO("three same-register fetches of one stream");
    requireMatchesPatch(inputsOf(wordsOf({ 0x00104004, 0x00114005, 0x00124006 }),
                                 templatesOf({ { (1U << 19) | (2U << 12), 0x6A8, 0 }, { (1U << 19) | (2U << 12), 0x6A8, 0 }, { (1U << 19) | (2U << 12), 0x6A8, 0 } }),
                                 declarationOf({ { 0, 0, kUvType, 4, 0 }, { 0, 4, kUvType, 4, 1 }, { 0, 8, kUvType, 4, 2 } })),
                        code);
    UNSCOPED_INFO("an empty declaration makes every record a default");
    {
        const auto plan = PlanVertexFetchReplay(inputsOf(wordsOf({ 0x3, 0x00104006, 0x0010B007 }), standardTemplates(), {}));
        REQUIRE((plan.ok && plan.writes.size() == 3));
        for (const auto& write : plan.writes)
            REQUIRE((write.declarationElement == kNoDeclarationElement && (write.words[0] >> 20 & 0x7F) == 95 && (write.words[2] & 0xFF) == 7));
    }
}

TEST_CASE("vertex_fetch_replay_sparse_bytes", "[ctest][vertex-fetch-replay]")
{
    const auto            code = patternCode(11);
    Bytes                 out;
    VertexFetchReplayPlan plan;
    const auto            in = inputsOf(wordsOf({ 0x3, 0x00104006, 0x0010B007 }), standardTemplates(), layoutA());
    REQUIRE(replayed(in, code, out, plan));
    UNSCOPED_INFO("exactly the three record slots change, each by the written words");
    REQUIRE(plan.writes.size() == 3);
    for (unsigned slot = 0; slot < 11; ++slot)
    {
        const auto write = std::ranges::find_if(plan.writes, [&](const auto& w)
                                                {
                                                    return w.slot == slot;
                                                });
        for (unsigned lane = 0; lane < 3; ++lane)
            REQUIRE(get(out, slot * 12 + lane * 4) == (write == plan.writes.end() ? get(code, slot * 12 + lane * 4) : write->words[lane]));
    }
    UNSCOPED_INFO("the ungrouped position fetch keeps record 0 slot, dword stride 7 and offset 0");
    REQUIRE((plan.writes[0].slot == 3 && plan.writes[0].sourceRecord == 0 && (plan.writes[0].words[2] & 0xFF) == 7 && (plan.writes[0].words[2] >> 8 & 0x7FFFFF) == 0));
    UNSCOPED_INFO("the UV fetch carries its declared byte offset in dwords");
    REQUIRE((writeOf(plan, 1).words[2] >> 8 & 0x7FFFFF) == (16U >> 2));

    UNSCOPED_INFO("a template top word 2 bit survives the patch");
    auto marked = standardTemplates();
    put(marked, 8, 0x80000000);
    const auto markedPlan = PlanVertexFetchReplay(inputsOf(wordsOf({ 0x3, 0x00104006, 0x0010B007 }), marked, layoutA()));
    REQUIRE((markedPlan.ok && (markedPlan.writes[0].words[2] & 0x80000000)));

    UNSCOPED_INFO("a nonzero stream changes the stride and fetch constant of its own record only");
    auto zero                 = inputsOf(wordsOf({ 0x3, 0x00104006, 0x0010B007 }), standardTemplates(), layoutA());
    auto streamed             = inputsOf(wordsOf({ 0x3, 0x00104006, 0x0010B007 }), standardTemplates(), declarationOf({ { 1, 0, kPositionType, 0, 0 }, { 0, 16, kUvType, 4, 0 }, { 0, 24, kColorType, 11, 0 } }));
    streamed.streamStrides[1] = 9;
    const auto zeroPlan       = PlanVertexFetchReplay(zero);
    const auto streamPlan     = PlanVertexFetchReplay(streamed);
    REQUIRE((zeroPlan.ok && streamPlan.ok));
    const auto &a = writeOf(zeroPlan, 0), &b = writeOf(streamPlan, 0);
    REQUIRE((a.slot == b.slot && a.words[1] == b.words[1] && (a.words[2] ^ b.words[2]) == (7U ^ 9U) && (a.words[0] ^ b.words[0]) != 0 && ((a.words[0] ^ b.words[0]) & ~0x07F00000U) == 0));
    REQUIRE((writeOf(zeroPlan, 1).words == writeOf(streamPlan, 1).words && writeOf(zeroPlan, 2).words == writeOf(streamPlan, 2).words));
    UNSCOPED_INFO("a stream past the stride table is refused");
    streamed.streamStrides.resize(1);
    const auto refused = PlanVertexFetchReplay(streamed);
    REQUIRE((!refused.ok && refused.error == "vertex_fetch_stream_stride" && refused.writes.empty()));

    UNSCOPED_INFO("no records: the guest returns before storing");
    const auto none = PlanVertexFetchReplay(inputsOf({}, {}, layoutA()));
    REQUIRE((none.ok && none.writes.empty()));
    REQUIRE((replayed(inputsOf({}, {}, layoutA()), code, out, plan) && out == code));
}

TEST_CASE("vertex_fetch_replay_duplicates", "[ctest][vertex-fetch-replay]")
{
    const auto            code = patternCode(11);
    Bytes                 out;
    VertexFetchReplayPlan plan;
    UNSCOPED_INFO("two records naming one slot: both writes, in record order, the later one wins");
    const auto sameSlot = inputsOf(wordsOf({ 0x3, 0x00104003, 0x0010B007 }), standardTemplates(), layoutA());
    REQUIRE(replayed(sameSlot, code, out, plan));
    REQUIRE((plan.writes.size() == 3 && plan.writes[0].slot == 3 && plan.writes[1].slot == 3));
    for (unsigned lane = 0; lane < 3; ++lane)
        REQUIRE(get(out, 3 * 12 + lane * 4) == plan.writes[1].words[lane]);
    UNSCOPED_INFO("the existing patch refuses that form, so its refusal is not the helper claim");
    Bytes                         patched;
    std::vector<PatchedFetchSite> sites;
    std::string                   error;
    REQUIRE((!referencePatch(sameSlot, code, 28, patched, sites, error) && error == "adapter_fetch_code_offset"));

    UNSCOPED_INFO("two records of one semantic both read the same element; the guest has no check");
    const auto sameElement = inputsOf(wordsOf({ 0x3, 0x00104004, 0x00104005 }), standardTemplates(), layoutA());
    const auto elementPlan = PlanVertexFetchReplay(sameElement);
    REQUIRE((elementPlan.ok && elementPlan.writes.size() == 3));
    REQUIRE((writeOf(elementPlan, 1).declarationElement == 1 && writeOf(elementPlan, 2).declarationElement == 1));
    REQUIRE((!referencePatch(sameElement, code, 28, patched, sites, error) && error == "adapter_duplicate_fetch_semantic"));
}

TEST_CASE("vertex_fetch_replay_refusals", "[ctest][vertex-fetch-replay]")
{
    const auto code  = patternCode(11);
    const auto good  = inputsOf(wordsOf({ 0x3, 0x00104006, 0x0010B007 }), standardTemplates(), layoutA());
    const auto check = [&](const char* name, VertexFetchReplayInputs in, const char* reason)
    {
        UNSCOPED_INFO(name);
        auto plan = PlanVertexFetchReplay(in);
        REQUIRE((!plan.ok && plan.error == reason && plan.writes.empty()));
        Bytes out = code;
        REQUIRE((!ApplyVertexFetchReplay(plan, out) && out == code));
    };
    REQUIRE(PlanVertexFetchReplay(good).ok);
    {
        auto in      = good;
        in.codeSlots = 7;
        check("a record slot beyond the destination", in, "vertex_fetch_code_extent");
        in.codeSlots = 8;
        REQUIRE(PlanVertexFetchReplay(in).ok);
    }
    {
        auto in      = good;
        in.records   = Bytes(33 * 4);
        in.templates = Bytes(33 * 12);
        check("more than 32 records", in, "vertex_fetch_count");
    }
    {
        auto in = good;
        in.templates.resize(24);
        check("templates short of the records", in, "vertex_fetch_input_extent");
    }
    {
        auto in = good;
        in.records.pop_back();
        check("a partial record word", in, "vertex_fetch_record_extent");
    }
    {
        auto in = good;
        in.declaration.push_back(0);
        check("a partial declaration element", in, "vertex_fetch_input_extent");
    }
    {
        auto in = good;
        in.swizzleTable.resize(15);
        check("a short swizzle table", in, "vertex_fetch_input_extent");
    }
    {
        auto in = good;
        in.formatTable.resize(63);
        check("a short format table", in, "vertex_fetch_input_extent");
    }
    {
        auto in          = good;
        in.streamStrides = Bytes(17);
        check("more than 16 stream strides", in, "vertex_fetch_input_extent");
    }
    {
        auto in = good;
        in.streamStrides.clear();
        check("no stride table", in, "vertex_fetch_stream_stride");
    }
    {
        auto in        = good;
        in.declaration = Bytes(33 * 12);
        check("more than 32 declaration elements", in, "vertex_fetch_declaration_extent");
    }
    {
        UNSCOPED_INFO("odd swizzle-table entries are accepted: the uninitialized stack bit never reaches the output");
        auto in         = good;
        in.swizzleTable = Bytes(16, 0xFF);
        REQUIRE(PlanVertexFetchReplay(in).ok);
    }
    {
        UNSCOPED_INFO("no records succeeds before any other extent is examined, as the guest returns first");
        VertexFetchReplayInputs in;
        in.templates    = Bytes(5);
        in.declaration  = Bytes(7);
        in.swizzleTable = Bytes(3);
        in.formatTable  = Bytes(1);
        const auto plan = PlanVertexFetchReplay(in);
        REQUIRE((plan.ok && plan.writes.empty()));
        in.records = Bytes(2);
        REQUIRE((!PlanVertexFetchReplay(in).ok && PlanVertexFetchReplay(in).error == "vertex_fetch_record_extent"));
    }
    {
        // The refusal comes before any write even when only a later record fails.
        auto in    = good;
        in.records = wordsOf({ 0x3, 0x00104006, 0x0010BFFF });
        check("a late record beyond the destination leaves no earlier write", in, "vertex_fetch_code_extent");
    }
    UNSCOPED_INFO("a caller-built plan cannot wrap the offset: a slot above 0xFFF is refused whatever the span");
    {
        VertexFetchReplayPlan built;
        built.ok = true;
        built.writes.push_back({ 0x1000, 0, 0, { 1, 2, 3 } });
        Bytes big = patternCode(0x1001), bigBefore = big;
        REQUIRE((!ApplyVertexFetchReplay(built, big) && big == bigBefore));
        built.writes[0].slot = 0x15555556;
        Bytes small = patternCode(4), smallBefore = small;
        REQUIRE((!ApplyVertexFetchReplay(built, small) && small == smallBefore));
        built.writes[0].slot = 0xFFF;
        Bytes edge           = patternCode(0x1000);
        REQUIRE(ApplyVertexFetchReplay(built, edge));
        REQUIRE((get(edge, 0xFFF * 12) == 1 && get(edge, 0xFFF * 12 + 8) == 3));
    }
    UNSCOPED_INFO("a write beyond the supplied microcode is refused whole");
    VertexFetchReplayPlan plan   = PlanVertexFetchReplay(good);
    Bytes                 small  = patternCode(7);
    const auto            before = small;
    REQUIRE((!ApplyVertexFetchReplay(plan, small) && small == before));
}

namespace
{

// Guest memory as byte regions; a read must lie inside one and outside every block.
struct Guest
{
    std::map<std::uint64_t, Bytes>                       regions;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> blocked;
    std::uint32_t                                        shortAt = 0;

    GuestMemoryRead reader() const
    {
        return [this](std::uint64_t address, std::uint64_t size, bool physical) -> GuestBytes
        {
            REQUIRE(!physical);
            for (const auto& [at, length] : blocked)
                if (address < at + length && at < address + size)
                    return GuestBytes{};
            for (const auto& [base, bytes] : regions)
                if (address >= base && address + size <= base + bytes.size())
                {
                    const auto first = bytes.begin() + static_cast<std::ptrdiff_t>(address - base);
                    const auto count = address == shortAt ? size - 1 : size;
                    return GuestBytes(Bytes(first, first + static_cast<std::ptrdiff_t>(count)));
                }
            return GuestBytes{};
        };
    }
};

constexpr std::uint32_t kStack = 0x7FFF0000, kObject = 0x40000, kDeclaration = 0x50000, kStrides = 0x50400, kMetadataAt = 0x600, kRecordsAt = 0x700;

// A shader object whose variant `variant` is the shader of `standard`.
Guest guestFor(const VertexFetchReplayInputs& in, std::uint32_t variant)
{
    Guest guest;
    Bytes object(0x1000);
    put(object, (variant + 112) * 8, kMetadataAt - 872);
    put(object, 32, 0x70000000);
    std::copy(in.templates.begin(), in.templates.end(), object.begin() + variant * 416 + 68);
    const auto count = static_cast<std::uint32_t>(in.records.size() / 4);
    put(object, kMetadataAt, 0x2C0);
    put(object, kMetadataAt + 4, in.codeSlots * 12);
    put(object, kMetadataAt + 24, (kRecordsAt - kMetadataAt) / 4 - 9);
    put(object, kMetadataAt + 28, count);
    std::copy(in.records.begin(), in.records.end(), object.begin() + kRecordsAt);
    guest.regions[kObject] = object;
    Bytes declaration(52 + in.declaration.size());
    put(declaration, 24, static_cast<std::uint32_t>(in.declaration.size() / 12));
    std::copy(in.declaration.begin(), in.declaration.end(), declaration.begin() + 52);
    guest.regions[kDeclaration] = declaration;
    guest.regions[kStrides]     = in.streamStrides;
    guest.regions[0x82091394]   = in.swizzleTable;
    guest.regions[0x820913A8]   = in.formatTable;
    return guest;
}

} // namespace

TEST_CASE("vertex_fetch_replay_reads_inputs", "[ctest][vertex-fetch-replay]")
{
    const auto in = inputsOf(wordsOf({ 0x3, 0x00104006, 0x0010B007 }), standardTemplates(), layoutB(), 7, 11);
    for (const std::uint32_t variant : { 0U, 1U })
    {
        const auto              guest = guestFor(in, variant);
        VertexFetchReplaySource source;
        std::string             error;
        UNSCOPED_INFO("variant " << variant);
        REQUIRE(ReadVertexFetchReplayInputs(guest.reader(), { kObject, variant, kDeclaration, kStrides, kStack }, source, error));
        REQUIRE((source.inputs.records == in.records && source.inputs.templates == in.templates && source.inputs.declaration == in.declaration));
        REQUIRE((source.inputs.streamStrides == in.streamStrides && source.inputs.swizzleTable == in.swizzleTable && source.inputs.formatTable == in.formatTable));
        UNSCOPED_INFO("the destination is the code base plus the metadata offset, and its extent the code size");
        REQUIRE((source.codeAddress == 0x700002C0 && source.inputs.codeSlots == 11));
        const auto            code = patternCode(11);
        Bytes                 read, direct;
        VertexFetchReplayPlan plan;
        REQUIRE(replayed(source.inputs, code, read, plan));
        REQUIRE(replayed(in, code, direct, plan));
        REQUIRE(read == direct);
    }

    const auto good  = guestFor(in, 0);
    const auto fails = [&](const char* name, const Guest& guest, const char* reason)
    {
        VertexFetchReplaySource source;
        source.codeAddress = 5;
        std::string error;
        UNSCOPED_INFO(name);
        REQUIRE((!ReadVertexFetchReplayInputs(guest.reader(), { kObject, 0, kDeclaration, kStrides, kStack }, source, error) && error == reason));
        REQUIRE((source.codeAddress == 0 && source.inputs.records.empty() && source.inputs.templates.empty()));
    };
    const auto blocking = [&](std::uint64_t address, std::uint64_t size)
    {
        auto guest = good;
        guest.blocked.push_back({ address, size });
        return guest;
    };
    fails("no shader object", blocking(kObject + 896, 4), "vertex_fetch_object_unreadable");
    fails("protected metadata", blocking(kObject + kMetadataAt, 32), "vertex_fetch_metadata_unreadable");
    fails("protected records", blocking(kObject + kRecordsAt, 12), "vertex_fetch_records_unreadable");
    fails("protected templates", blocking(kObject + 68, 36), "vertex_fetch_templates_unreadable");
    fails("protected code base word", blocking(kObject + 32, 4), "vertex_fetch_object_unreadable");
    fails("protected declaration header", blocking(kDeclaration + 24, 4), "vertex_fetch_declaration_unreadable");
    fails("protected declaration elements", blocking(kDeclaration + 52, 36), "vertex_fetch_declaration_unreadable");
    fails("protected stride table", blocking(kStrides, 16), "vertex_fetch_stream_stride_unreadable");
    fails("protected swizzle table", blocking(0x82091394, 16), "vertex_fetch_table_unreadable");
    fails("protected format table", blocking(0x820913A8, 64), "vertex_fetch_table_unreadable");
    {
        auto guest    = good;
        guest.shortAt = kObject + 68;
        fails("a short read is not the bytes asked for", guest, "vertex_fetch_templates_unreadable");
    }
    {
        auto guest = good;
        put(guest.regions[kObject], kMetadataAt + 28, 33);
        fails("more than 32 records", guest, "vertex_fetch_count");
    }
    {
        auto guest = good;
        put(guest.regions[kObject], kMetadataAt + 4, 133);
        fails("a code size that is not whole slots", guest, "vertex_fetch_code_extent");
    }
    {
        auto guest = good;
        put(guest.regions[kDeclaration], 24, 33);
        fails("more than 32 declaration elements", guest, "vertex_fetch_declaration_extent");
    }

    // The destination is [address, address + 132): the guest rereads each record
    // while it copies and skips a copy aimed at its stack scratch, so the reader
    // refuses a destination touching any input or the routine's frame.
    const auto atCode = [&](std::uint64_t address)
    {
        auto guest = good;
        put(guest.regions[kObject], 32, static_cast<std::uint32_t>(address - 0x2C0));
        return guest;
    };
    const auto accepts = [&](const char* name, const Guest& guest)
    {
        VertexFetchReplaySource source;
        std::string             error;
        UNSCOPED_INFO(name << ": " << error);
        REQUIRE(ReadVertexFetchReplayInputs(guest.reader(), { kObject, 0, kDeclaration, kStrides, kStack }, source, error));
    };
    fails("destination over the records", atCode(kObject + kRecordsAt + 4), "vertex_fetch_code_overlaps_input");
    fails("destination over the templates", atCode(kObject + 60), "vertex_fetch_code_overlaps_input");
    fails("destination over the declaration", atCode(kDeclaration + 40), "vertex_fetch_code_overlaps_input");
    fails("destination over the stride table", atCode(kStrides + 4), "vertex_fetch_code_overlaps_input");
    fails("destination over the swizzle table", atCode(0x82091394 + 8), "vertex_fetch_code_overlaps_input");
    fails("destination over the format table", atCode(0x820913A8 + 60), "vertex_fetch_code_overlaps_input");
    fails("destination over the metadata", atCode(kObject + kMetadataAt + 8), "vertex_fetch_code_overlaps_input");
    fails("destination over its own base word", atCode(kObject + 32 - 8), "vertex_fetch_code_overlaps_input");
    fails("destination inside the frame", atCode(kStack - 100), "vertex_fetch_code_overlaps_stack");
    fails("destination reaching the frame spill", atCode(kStack - 600 - 131), "vertex_fetch_code_overlaps_stack");
    accepts("destination ending where the frame spill begins", atCode(kStack - 600 - 132));
    accepts("destination starting at the caller frame", atCode(kStack));
    accepts("destination right after the records", atCode(kObject + kRecordsAt + 12));
    fails("destination end reaching 2^32", atCode(0xFFFFFFF0ULL), "vertex_fetch_address_wrap");
    {
        // The snapshot a caller derives its keys and alias ranges from: the metadata bytes and every range read.
        VertexFetchReplaySource source;
        std::string             error;
        UNSCOPED_INFO(error);
        REQUIRE(ReadVertexFetchReplayInputs(good.reader(), { kObject, 0, kDeclaration, kStrides, kStack }, source, error));
        REQUIRE(source.metadata.size() == 32);
        REQUIRE(source.inputs.streamStrides.size() == 16);
        const auto has = [&](std::uint64_t first, std::uint64_t size)
        {
            return std::any_of(source.reads.begin(), source.reads.end(), [&](const auto& range)
                               {
                                   return range.first == first && range.size == size;
                               });
        };
        REQUIRE(has(kObject + kMetadataAt, 32));
        REQUIRE(has(kStrides, 16));
        REQUIRE(has(0x82091394, 16));
        REQUIRE(has(0x820913A8, 64));
    }
    {
        // A one-record list at 0xFFFFFFFC ends at 2^32, where the guest's end pointer wraps to zero.
        auto guest = good;
        put(guest.regions[kObject], kMetadataAt + 28, 1);
        put(guest.regions[kObject], kMetadataAt + 24, (0xFFFFFFFCU - (kObject + kMetadataAt)) / 4 - 9);
        guest.regions[0xFFFFFFFC] = Bytes(4);
        fails("a record list whose end wraps", guest, "vertex_fetch_address_wrap");
    }
    {
        auto guest = good;
        put(guest.regions[kObject], kMetadataAt + 28, 0);
        for (const auto address : { std::uint64_t(kDeclaration), std::uint64_t(kStrides), std::uint64_t(0x82091394), std::uint64_t(0x820913A8) })
            guest.regions.erase(address);
        VertexFetchReplaySource source;
        std::string             error;
        UNSCOPED_INFO("no records: only the object and metadata are read, as the guest returns first: " << error);
        REQUIRE(ReadVertexFetchReplayInputs(guest.reader(), { kObject, 0, kDeclaration, kStrides, kStack }, source, error));
        REQUIRE((source.codeAddress == 0x700002C0 && source.inputs.records.empty() && source.inputs.codeSlots == 11));
        const auto plan = PlanVertexFetchReplay(source.inputs);
        REQUIRE((plan.ok && plan.writes.empty()));
    }
    {
        // A zero count still runs the guest prologue, which stores into [sp-600, sp).
        auto zero = good;
        put(zero.regions[kObject], kMetadataAt + 28, 0);
        auto inFrame = zero;
        put(inFrame.regions[kObject], 32, kStack - 592 - 0x2C0);
        fails("no records, destination in the frame", inFrame, "vertex_fetch_code_overlaps_stack");
        UNSCOPED_INFO("no records: the code size and address do not matter");
        auto odd = zero;
        put(odd.regions[kObject], kMetadataAt + 4, 133);
        put(odd.regions[kObject], 32, 0xFFFFFFF0U - 0x2C0);
        VertexFetchReplaySource source;
        std::string             error;
        REQUIRE(ReadVertexFetchReplayInputs(odd.reader(), { kObject, 0, kDeclaration, kStrides, kStack }, source, error));
        auto wrapped = zero;
        put(wrapped.regions[kObject], 32, 0xFFFFFFF0U - 0x2C0);
        REQUIRE(ReadVertexFetchReplayInputs(wrapped.reader(), { kObject, 0, kDeclaration, kStrides, kStack }, source, error));
    }
    {
        // A one-word record list inside the frame: the guest's scratch stores overwrite it.
        auto guest = good;
        put(guest.regions[kObject], kMetadataAt + 28, 1);
        put(guest.regions[kObject], kMetadataAt + 24, (kStack - 496 - (kObject + kMetadataAt)) / 4 - 9);
        guest.regions[kStack - 496] = Bytes{ 0, 0, 0, 1 };
        fails("a record list at sp-496", guest, "vertex_fetch_input_overlaps_stack");
        guest.regions[kStack - 496] = Bytes{ 0, 0, 0, 1 };
        put(guest.regions[kObject], kMetadataAt + 24, (kStack - 600 - 4 - (kObject + kMetadataAt)) / 4 - 9);
        guest.regions[kStack - 604] = Bytes{ 0, 0, 0, 1 };
        VertexFetchReplaySource source;
        std::string             error;
        UNSCOPED_INFO("a record list just below the frame is outside it: " << error);
        REQUIRE(ReadVertexFetchReplayInputs(guest.reader(), { kObject, 0, kDeclaration, kStrides, kStack }, source, error));
    }
}

namespace
{

Bytes hexOf(const char* text)
{
    Bytes bytes;
    for (; text[0] && text[1]; text += 2)
    {
        const auto digit = [](char c)
        {
            return static_cast<std::uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
        };
        bytes.push_back(static_cast<std::uint8_t>(digit(text[0]) << 4 | digit(text[1])));
    }
    return bytes;
}

// Each expected code image is what the recompiled 0x826AD150
// (generated/default/rerevved_recomp.3.cpp:12695-13533) leaves in the microcode
// when its instructions run one by one on this memory, starting from
// patternCode(codeSlots). The halfword at r1+80 it reads uninitialized was varied
// (0x00, 0x55, 0xFF) with no change to any image. The cases cover the 32-record
// size, the sort's format-size tie break (13309..13342), the coalescing span of
// 8 and 9 (13439..13456), the type swizzle fold (12861..12944), the preserved and
// cleared top bits of all three words, a missing element (fetch constant 95) and
// nonzero streams.
struct GuestCase
{
    const char*   name;
    std::uint32_t codeSlots;
    const char *  records, *templates, *declaration, *strides, *swizzle, *format, *expected;
};

const GuestCase kGuestCases[] = {
    { "coalesce_span8_merges", 8, "105010031e70400620005004068040051cd02002", "46e5114cf3ed4034f95ea74746e5114c0bdd01ef45b791ea76abf4c374158dfc8ffd55601f6e7ae17cb6ad3616491a2b76abf4c32b8703c615059032", "0000001897119be9350400d40000000caec93803e1020144000000185c7516d7700400c9", "08080106040207060105040207090909", "e0001c00038000700008000a0008000e", "01010301010102020500050104040105010102000202020201040500030203030201000005010501010202010005000104020202030502010401040202010501", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae145fbf4c32b8609e4000000087df5114cb3c649248000000845fbf4c3340689fc8000000805fe7ae13ca9b9240000060845f5114c4be93def000006088c939aa1a8afb6bdc4cbd2d9" },
    { "coalesce_span9_stays_apart", 9, "13b050073a50100304b120061a5040053ec020040f612002", "1053ba883aeb25563e3bc7621053ba887dd7268d231c97c27f0f089c48ff33f9ece232cc9011def8c13579fb3808799a1053ba88d2c5c22264434f6682143d18c85f59dc1fd2362c", "0000001462364a5f6405000b00010008dc9d7fb14f020019", "03090401080000090000000402030906", "e0001c00038000700008000a0008000e", "02040202010203030002010101040105000200010401010101050302020101040001020202030202050002000203050500000201010103020002050005040202", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae185f43d18884649ec0000000305f3ba883adf2d740000050303f3ba8892f1f7e50000020985f1def8c10649fd0000000355ff089c08c609fc8000000305f3ba883dc60b2500000003e0e7eef5fc030a11181f262d" },
    { "sort_size_tiebreak", 9, "395050050a0030023fd02007385040033780100404103006", "486b1efbf6835bb9b0cf6bb1fd96a0810b54a790c32735b144670b728efb03a90c4ba5f8486b1efb7765952af843487c5722133daae92b4af3639460486b1efbed056e5207f2a175", "", "07010706090606080404060505050607", "cc1c360a9af38063b57cf000d4798385", "02010205020201040201010004000002030305040401020105030005000401040104000502010401050404040302010200030004030201040001020505000205", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1c5f6a0814b468b6f8000000745fb1efb37468be58000000745f2133deac6092d8000000745fb1efbb68649758000000745fb1efbed064d6d0000000745f70b72cec60b6500000007e0e7eef5fc030a11181f262d" },
    { "sort_size_tiebreak_other", 5, "1350100210904003", "6c4a2b4464223e45ecf95e8dd2840eb1391f2c6e59f12c79", "000000001d16455b050200fc00000008efb46748bd0200c4000100185136c4d8e0050024000000004948b74d5603006d", "01060805070004080307090209010500", "e0001c00038000700008000a0008000e", "05050005020403020202020201030102010301050101030101030100000402040202020205050504040302010000040102050504020204040204010105020201", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae155fa2b4424060f2580000001c5f40eb17906092c0000000190979ea5acb3bac1c8cfd6dd" },
    { "type_swizzle_fold", 6, "06d120023290200329c04004", "f7a20e45986ce3bcd720f457f7a20e456b35ed33bcbc0d8bf7a20e452c8ee480855f2d13", "0000000029cb65843904002300000004898d877f3f0201ec0000000202cdb2ae6d0300bf0000000cc0207347880201d3", "00000500040201030802020700000605", "27c9c8ec97a7b7a4b0c3f606d5aa3c20", "03030102010105000201020201010402010202030202010002000202030202000202020102010501000403050401000101040501000102010201020300040304", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e5f20e452b06cb6e80000000c5f20e45d87fff6580000100c5f20e452c84d6ff80000000e4ebf2f900070e151c232a31" },
    { "type_swizzle_fold_other", 5, "1f50400307004002", "57bbd2303f86232724dab6c857bbd2300bb0b1c341e1a93b", "0000001c03027079df04001e00000004cb2464258e02010d00010010016b9eea480300f2", "07070308040604030601080307040907", "658dc940e4989d17d814236c97066dac", "04030402000302020103040501050104000103040305020403020201020302020101010402000202040005030302020104030104050405020303020102010405", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae145fbd2300bb98fff0000070745fbd2303fb90dff0000070790979ea5acb3bac1c8cfd6dd" },
    { "missing_element_default", 5, "160050032ba02002", "73da58e654448babfde30c43ac18046e9fa67a84f8f6c203", "", "01000603060106090907040507090701", "e0001c00038000700008000a0008000e", "03000403000102050301040105020103020401030100030405020400020002030205010403010400050204010205000103000204000205000201030200030101", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae185f8046e9f864b248000000145fa58e614468b2d8000000190979ea5acb3bac1c8cfd6dd" },
    { "nonzero_stream", 6, "2e2030043350200214905003", "95046af32d522a59fea1f08bb641fea5ed1cb8f4c14d246dcd927c5007c16a901c3dba4a", "000000045b0ecd716905002700020000cb366d319e0300180000000092a068639401004f", "08080603070907070907070604050907", "6d31f2f55d5d028f2b39997764c2fa24", "02010002010202000204010103030001050002050205020400030201020501010001010001010300000101030502030503010202050400010005050105040205", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae181f46af32d711fff80000006c5f27c5007f15fb20000010885f1fea5ad068bed80000008e4ebf2f900070e151c232a31" },
    { "nonzero_stream_other", 7, "266120021b403005017030033df05004", "f0150911c4cfc4f15ae77075e53a8271492dca27b454024d2d5af891ff1bf7a278e049025c792e0e9d2bfb9f9e999823", "000200147029476a9703008600000014be16a65543020108", "08060307050505090904090505000605", "f953948c53acc301f64aff3ed608cdac", "01040300040204020001010203010100010101020100010102030403040401030404040103040503000503010002010101020200030500040301050502050105", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1c5f5091184d5edaf0000050801faf891ff2af16e0000050345f92e0e9d06cf2680000008d1fa8271092affef80000503383f464d545b626970777e85" },
    { "closing_record_pinned", 8, "37b030050e7040033b7030061b7040023fc12004", "6e9faa83dcbc3a8406b4f5a68e4db98f82d9d226b8c0b2a5cfae2a228fb7687c9c4765f5515c88441c65f95c3be4f2246e9faa83ce5d6a867d258cae", "000200142cb9cd434d050041", "09010600090604000009020802040909", "f4955cfc32b823be7a41200862306426", "03000205000401010101010404000404030302010103030502030202020102000303050400010201020201010505010202030303010101040101020004040105", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae145fc88445c46c93c0000000985fdb98fc2c6cfe58000000945ffaa838e46497d0000000945ffaa839c86097c00000009c5fe2a228f8649dc800000098c939aa1a8afb6bdc4cbd2d9" },
    { "sort_swaps", 6, "06d120023290200329c04004", "f7a20e45986ce3bcd720f457f7a20e456b35ed33bcbc0d8bf7a20e452c8ee480855f2d13", "0000000029cb65843904002300000004898d877f3f0201ec0000000202cdb2ae6d0300bf0000000cc0207347880201d3", "00000500040201030802020700000605", "27c9c8ec97a7b7a4b0c3f606d5aa3c20", "03030102010105000201020201010402010202030202010002000202030202000202020102010501000403050401000101040501000102010201020300040304", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e5f20e452b06cb6e80000000c5f20e45d87fff6580000100c5f20e452c84d6ff80000000e4ebf2f900070e151c232a31" },
    { "coalesce_taken", 8, "32101003089120022aa010040c4120050e805006", "36d23b83aa0bd6e9cf5d7080c2a2565acd82ec83b7926ef9c2a2565ac3e8c1163e75ee8a36d23b835fde7d9dca1b5740c5f341f86d8f7b59e8c6052f", "0000000cce745f79110300850000000c6e7e1554ae0201a1", "06060106000106090005070604020508", "de4082a285c87cf63cf82aada0112ef3", "02000201020501020202020402020300030502030102030102040304050203000102020002050101010200020005010104020304010200010104010204010003", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1c5f2565acd94dbef800003061df23b83aa06cff580000006c5f2565a83c6c9650000000605f23b831fd45b7f80000306c5f341f82d864dbd800000068c939aa1a8afb6bdc4cbd2d9" },
    { "odd_swizzle_entries", 9, "395050050a0030023fd02007385040033780100404103006", "486b1efbf6835bb9b0cf6bb1fd96a0810b54a790c32735b144670b728efb03a90c4ba5f8486b1efb7765952af843487c5722133daae92b4af3639460486b1efbed056e5207f2a175", "", "07010706090606080404060505050607", "cc1c360a9af38063b57cf000d4798385", "02010205020201040201010004000002030305040401020105030005000401040104000502010401050404040302010200030004030201040001020505000205", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1c5f6a0814b468b6f8000000745fb1efb37468be58000000745f2133deac6092d8000000745fb1efbb68649758000000745fb1efbed064d6d0000000745f70b72cec60b6500000007e0e7eef5fc030a11181f262d" },
    { "top_bits_all_ones", 8, "000000030010100400102005", "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff", "00000000ffffffff0001000000000010ffffffff00020000", "07030303030303030303030303030303", "e0001c00038000700008000a0008000e", "00010102020304050001010202030405000101020203040500010102020304050001010202030405000101020203040500010102020304050001010202030405", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e35c5ffffffbfc6cfff80000007c5ffffffbfffffff80000007c5ffffffbfffffff80000407383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9" },
    { "top_bits_all_zero", 8, "000000030010100400102005", "000000000000000000000000000000000000000000000000000000000000000000000000", "00000000ffffffff0001000000000010ffffffff00020000", "07030303030303030303030303030303", "e0001c00038000700008000a0008000e", "00010102020304050001010202030405000101020203040500010102020304050001010202030405000101020203040500010102020304050001010202030405", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e3505f00000000609240000000705f00000003f3fff0000000705f00000003f3fff00000407383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9" },
    { "thirty_two_records", 35, "36505016114040143500400b21e040203370201f2f8050182c204006094050093b10301a1ef010192a80200d388030030a80100f203020102670501527d0101e25c0200a05c0202131c050041d5030053800301739b1200c3181201d3f10500e2220301235e0500806b1201b0d8050072530401128c0401c3e30200205105013", "32833106d3cdfaf7144f0b6a536e95df59f63b7eefd59629f959567c67714350c045596e328331066713ac59bcf75d50536e95df0d5f1c837eed8e76328331061e2e8b1b418bccad32833106d295ae69b123fc33536e95df04653cb9d7efff9e6a5cc84a93596ea4002e970a536e95dfb374b7ec0219ea461d0b6d6ddd32cfe463e7fced3d47dad542f37bcb35be2308536e95dff5502768de04285bf788956efb4685979399468a328331069927dcc3d6d66e3a3283310649a2628c742826dc536e95df04d0d892bc30d6cb536e95df82a93cd6343b34c4536e95dff38b6874aa04f3108853d3bfb1fd721bd16173f06d98b540d86f15404043cf4bdba65a44860bb23f52cf2b4832833106c13e2e1ab9801004c7fbe4f7a7cd0ba186402f8c3283310660e75e3cf86e2c6c4f26a37aecc6592d14321c1c32833106edf3ccd3c813ff1f96bfd8d69f8791a18f9fa5ec536e95dfdb245136b8774523536e95df455c376ecb5a15ff32833106162e9092e13698e6536e95df0c128705732951cd", "000000044ad5cfbc8e0200ff000000088e4edc9080040000", "02070608010600010006020004090402", "ab1f167911d80b898cf7ffbbfd85bacb", "04010105020303050202050404020401020203030402030202030201030102050202050201050102020100020404040401050305050401040404020002020505", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae155fe95df0c0689fd0000000205f7dad502c64b6c0000000245fe95df44fcf76d8000010245fe95dfc2bc3fef0000010205f33106d2908f7d8000020285ffd8d6df868fbd8000000245f6a37aecc64fed0000000245fe95df04460d6d8000000245fe95dff3864f7780000002c5f9567c67504bff80000202d5f65a4486068bed0000000205fb6d6d9d3cffdb00000102c5fbe4f7e7c60bbd8000000245fe95dfb546096f80000002c5f8956ebb7cbbef8000010245fe95dfdb104fff8000020215f3310620c64bef8000000205f33106563cbf6d8000010245fe95df59d00fff8000020205f331069906cd3c800000021df3310693c6cb350000000245f8b54098460b7f0000000245fe95df4d7c3f7f0000010245fe95dff346896f0000000255fcc84a93464b7f000000021df33106adc6cd2c8000000245fe95df05500dff8000020205f33106c1060be58000000215f3310609864b6f000000021df331061e068be40000000205f3310667108f758000020285f3d3bff1c64be480000002686f767d848b9299a0a7aeb5" },
    { "thirty_two_records_other", 35, "2540401724f0500e0db0400b05a0400c1eb0500618b0301b07c120042f90400a39c120203180400705f0300d268030133f7020150b90401f01c020101f7120193c11201c0880301e30c0200317b010211110201a2981200833b020092910500f06f120161de050120800300508c040140f40401115b010021850301827c0201d", "b3bb764508135e5ca9af3d85b823d9832a3443b72dd31f50053b06550d748d59bdf1cca9053b0655a36e4eb873385f841d4328258b85be227ac0b14c9736bf92764ef7bc189c8e0c9140ee5a48ad48e1ce694edf053b06555d9057fabd31e9d10b49c32b06d8f504f7bc3c79d3715d84d95e428e066e8eccbae01f72befce025acd616de9140ee5a4e0b9dcd54b79af1053b06557d1cfa619836e66a7bd4e856f2facf5068be3b740cc5224c2b863689041884f8053b06558232b967174d93498b8bf59d1888b6749c42dd447629b2c7f6315b57dfec3839053b0655c168f5b14be45735858b56b241effb8d03ec2b0b053b065540e3c59fb966bb4d053b0655dbebc96bae4bee199140ee5aca8da707b4093ed1053b065521268afa1f9aac37eb4b62b14f1c066c37e0d6188b212db745a79d2bae73c4189140ee5a1df80833833cd88e9140ee5a730a508e466aa2109140ee5ac6207de87ed6c3549140ee5ac53b4267b6c9d9c5fac717a306612fbe33242425053b06551c3feca91877bd69", "0000001854a25ef45f0400a80001000459a71c571f020172000000080c4179924b05005700000010c5d18d8a2c020154", "02080905090809080202040702010801", "e0001c00038000700008000a0008000e", "04020402010205000405040402030001020200010202010504020403010002040302020002020301020005050103040004020201020004050004040302010000", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae185f0ee5ac50649278000000205fb0655c146c9240000000205fb06555db469fa8000060285f12db7459299288000020205f328258b929fa100000202c5f15d84997464940000060225fb065500c6c92f8000000285f0ee5aca868b278000000283f0ee5a089749218000010805fb06554d74a9628000060205fb0655a3746ebf00000602a5f01f72bec6c92580000002adf3d9832a1257270000020205fb065521129a390000020245f4e856f2f4ef570000060285f0ee5ac63469ef00000602bdf0ee5a1dc609258000000285f0ee5a4e0689e50000000285f0ee5a73346e940000060205fb06557d06cb2480000002c3fb62b10f17086c0000010885fb764508346ea480000602c5f717a306460f3c0000000203fb0655821789670000010803fb06559bd7c96c80000108bdf6bf923646cb3c0000000283fbf59d189788648000010805fb06551c06c92c0000000265f9b2c7b6064b67800000023df5224c2b860b240000000203f9c32b06d7cf3c8000010885fb56b241c6cb2500000002686f767d848b9299a0a7aeb5" },
    { "two_records_one_slot", 6, "0010100300102003", "001000000000068800000000001000000000068800000000", "00000000ffffffff0001000000000010ffffffff00020000", "07030303030303030303030303030303", "e0001c00038000700008000a0008000e", "00010102020304050001010202030405000101020203040500010102020304050001010202030405000101020203040500010102020304050001010202030405", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e3505f00000003f3fff0000040790979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31" },
    { "random_00", 7, "0cd030030b70400426d1200518502002", "3aa3d3f33827f004778a4399df1a55c9c6dc6da08d01e14d0ffb35ae289d25f26b2b561c2ffa160e0a5143b6ca5e9ef8", "00010010e827db7f6403005e00020002579d117b660300c2000100006bb12beeaf0400de0000001830be7566df0400d7", "08010809060203090802020601020800", "31cda36bc5e33c706394053ba4550d50", "05050505010002010502000001010501030201040002010101050301020204050302010505010100020100000305040105020202050403010001010101050201", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae105fa160e4a464bff8000000803f3d3f3383fffff00000401c3fa55c986ee7fdf800000010dfb35ae28860b7d00000008383f464d545b626970777e85" },
    { "random_01", 5, "3bc0500317c12002", "2cc4fdf8c9b5ce93310289fd32f8587b0b5f11269eee3553", "000100100de177f26202015e00000004aee3339396020191", "00020805000007020604020104070104", "e0001c00038000700008000a0008000e", "01000504010205010501050302030105040505010404020105030202050105030001020402020401050100010100030205040403010301050504000300050202", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae103f8587b0b723b248000040205f4fdf88986cf250000000090979ea5acb3bac1c8cfd6dd" },
    { "random_02", 7, "1d1010030b8030043d9010053c602002", "7f241afd8b594b60146e00627f241afdb8c44b15592bae6d7f241afdf243b36585d3e5caf1c16cb1ba7edb6a53187bd9", "000000040e317d61f505006a00020004ca36c9656d0200dc", "06090701040601040804080801050103", "e0001c00038000700008000a0008000e", "01020005040205050401020503020201020201010104010304050204010203010300020000010502020101010100020304030202000102010403020102000102", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1c1f16cb1ba65db6e0000010765f41afd8b464b640000000645f41afdf8c64b250000000645f41afdf246896580000006383f464d545b626970777e85" },
    { "random_03", 5, "3ed1200335912002", "027a382a428cc1fb31d6616f6d769a19a779466aa96cc33e", "00020018cb14460aa50200b700010010dd98b29fa50200ac0002001c4aa1961a90010012", "00080008090007000700000102070800", "e0001c00038000700008000a0008000e", "02050001000202020405050001010101030301010001020001050202050300010001010102040202030504040204000205000102040203010303020304010501", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae145f69a19e7464b2c800000000dfa382a0286c9fd0000000090979ea5acb3bac1c8cfd6dd" },
    { "random_04", 6, "0b1120023700100409912003", "1ee78c508acc84f88cb4756629f13e4d06f02c8e5ee08a9023cac42321dafac5b65a36d1", "000100185ee98896000400640000000008381874660400d4000000004a4c83f748030041", "04050609090508070100020908010904", "e0001c00038000700008000a0008000e", "02020005020101050105050103010201050000030205040001020201020401010102040202010103040303050302040202040402020003020205010000010103", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae105f78c508ac6897c8000000405fac42361c6cb658000000405f13e4d46c6092400000004e4ebf2f900070e151c232a31" },
    { "random_05", 6, "0a3050042b7030020b612003", "3407740ac038cddad4190c97eac2de2b15bb2189848e19e4e2b208cb6af2988fc28305ad", "0000001c2e300d546a01009e0000000231eca50d000300d2", "09020902080106090605010406010901", "e0001c00038000700008000a0008000e", "01010102050403010000010102030402050002020104010202020201040203010500010102020001050303010103020102000401020001020502040201050102", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1c5f2de2b558d132d80000009c5f208cb2ac689278000000915f7740a8006c9ec80000009e4ebf2f900070e151c232a31" },
    { "random_06", 4, "0ff12002", "26bd5fcbab603d43f4787799", "00020006c4c6ea7e80020165000000045f27976d1c040054", "01000500010808070607040908010701", "99821a73d5cd7d9decfbcc94be8fc63b", "00010402000101010100010401040102020401020103000105000303010502040500020002010105020201020200000300020504020504010101010100020304", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae101fd5fcbab7e2eff800001053c434a51585f666d747b8289" },
    { "random_07", 7, "313020032401200236b020052d005004", "83d6ebb40c31e08d286bd21983d6ebb4420ce134244ac4d483d6ebb46143c7f078284fc883d6ebb4ab39ed5b8132f025", "00000010307a332144010098000000042d6861b67d0200eb0001001c05843a445a030038000200008e139d1f52050070", "05030001030807090902020704020709", "e0001c00038000700008000a0008000e", "02020003020204020302020100000205030105030200000101010102020205050103020403050502010102000404050204030502020205040505010504010203", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae185f6ebb44c36d01d00000105adf6ebb40206c9240000000581f6ebb4ab1fd9528000000085f6ebb46176dbe000000105383f464d545b626970777e85" },
    { "random_08", 7, "039030041dc0100235a010051cf05003", "5e5553bc39a490fa70c0a4daf00981c85efe123c0f3b02751b8cb00e05ddd8ec8406383c5e5553bc720a5e6e3d669c2e", "00000000e76a7678ab02003a0001001001d70562b20201590001001809a80e97160400ba", "09000407070306030405060908050504", "49528e961e11f3fb0aa2a405f5851ebe", "03030200050202010502020101000101050404030100040105010502030401040000040203040404010402020304020200050401050202020102030201050103", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1c5f981c85ec60f7d0000000945f553bc32064ff6000000094df553bc39868b7d0000000905fcb00e45c6cb7580000009383f464d545b626970777e85" },
    { "random_09", 7, "10d04004189120033770300202104005", "e7d63da9ccd5df4cf21f7e0eb78107e837203ac00a3fb7c3b78107e8fd66f6c40244c3beb78107e8fbedfecf5768f203", "00000018613fca41e60100240000001c82caadbf610201e700000014bea41b726904007b", "02060803080604000200070602030600", "e0001c00038000700008000a0008000e", "00030201020201010001010000000501020102010502000303030301050105050205040001020403040200040303050401010303000201000402040201010001", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1bdf107e8bd46cb640000000285f107e8773f1a5b00000702d5f63da98cf2ff4c8000050285f107e8fbf2ff0f00000502383f464d545b626970777e85" },
    { "random_10", 9, "10f1200626e0300415e03002173120032e60300704803005", "aed80e7c13e5fc054f899899ae21deb2f60586c2163c3da26521139e2f4124503348b290aed80e7c679f08038d3cdd6caed80e7c7e6c9be73220f4b69d39920607c22f10b0a2fdf2", "0000001c499a98dad50500850002000007b7294084040005000000049da4af44b5040023", "03030701000302000306050103000909", "e0001c00038000700008000a0008000e", "03020300010000010403030505030004050100010102000501020502010201020101010202040102050501030103010100010205000004050102020005020101", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae17df1139e2f4609240000000385f80e7c678609258000000385f1deb2f6068b640000000385f9920607c60f2480000003bdf80e7c13c6c9250000000385f80e7c3e468be700000003e0e7eef5fc030a11181f262d" },
    { "random_11", 6, "1751200303f0500424503002", "17f1af4e5521788bb3ec917217f1af4e7784a7a68cfeac8ad2e852f3ecdecaedd984d7d9", "00020006f01d56d0d802002c000100000323a578b501005d000000063c3a7b42a90100f8", "01020802030602050705080604000403", "af5ed3bc293813e0311bdcc5eeaace5a", "00010403020305000501020104010103000104000005010202050400020502040205000501040101040005000203030305020205020103010101040300040500", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1c5f852f3acc6cd368000000125f1af4e15064b7c8000000105f1af4e7786896d80000001e4ebf2f900070e151c232a31" },
    { "random_12", 4, "3d005002", "495a104b91b963f8f6b9ce7f", "", "02060506080506040803030903030501", "3e60af16e76791654e1d234be5cb1c0f", "01010201030201020201020203030403040204020105050102050302010501040202030103010101010101050104020205010102030502010202010502050403", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae145fa104b91864ffc800000023c434a51585f666d747b8289" },
    { "random_13", 5, "0700100333903002", "b5b152730aecbc829f79f02f7c154bb92f71d7c88039a983", "00000014b55aab34e50300ea", "03050109060207010604020900090404", "e0001c00038000700008000a0008000e", "01050104050103010504020102020304040202020500030101050205010101010302030302040200000102000301010104050005050301020200040401030001", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae145f54bb92f74f7ea8000050385f152730ac689248000000390979ea5acb3bac1c8cfd6dd" },
};

} // namespace

TEST_CASE("vertex_fetch_replay_guest_bytes", "[ctest][vertex-fetch-replay]")
{
    for (const auto& c : kGuestCases)
    {
        UNSCOPED_INFO(c.name);
        VertexFetchReplayInputs in;
        in.records       = hexOf(c.records);
        in.templates     = hexOf(c.templates);
        in.declaration   = hexOf(c.declaration);
        in.streamStrides = hexOf(c.strides);
        in.swizzleTable  = hexOf(c.swizzle);
        in.formatTable   = hexOf(c.format);
        in.codeSlots     = c.codeSlots;
        Bytes                 out;
        VertexFetchReplayPlan plan;
        REQUIRE(replayed(in, patternCode(c.codeSlots), out, plan));
        REQUIRE(out == hexOf(c.expected));
    }
}
