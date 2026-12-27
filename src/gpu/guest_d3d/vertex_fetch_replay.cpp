#include "vertex_fetch_replay.h"

#include <algorithm>
#include <bit>
#include <numeric>
#include <stdexcept>

namespace rerevved::gpu::guest_d3d
{
namespace
{

constexpr unsigned      kMaxRecords    = 32;
constexpr unsigned      kMaxElements   = 32;
constexpr unsigned      kStreamStrides = 16;
constexpr std::uint32_t kSwizzleAt = 0x82091394, kFormatAt = 0x820913A8;
constexpr std::uint64_t kAddressEnd = 0x100000000ULL;
// The routine's 592-byte frame plus the 8-byte spill each copy makes below it.
constexpr std::uint64_t kFrameBytes = 592 + 8;

struct Refusal : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

void require(bool condition, const char* reason)
{
    if (!condition)
        throw Refusal(reason);
}

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    require(offset <= bytes.size() && bytes.size() - offset >= 4, "vertex_fetch_input_extent");
    return (std::uint32_t(bytes[offset]) << 24) | (std::uint32_t(bytes[offset + 1]) << 16) | (std::uint32_t(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

std::uint32_t mask(unsigned first, unsigned last)
{
    const auto left = UINT32_MAX >> first, right = UINT32_MAX << (31 - last);
    return first <= last ? left & right : left | right;
}

std::uint32_t rotate(std::uint32_t value, unsigned shift, unsigned first, unsigned last)
{
    return std::rotl(value, static_cast<int>(shift)) & mask(first, last);
}

std::uint32_t insert(std::uint32_t into, std::uint32_t value, unsigned shift, unsigned first, unsigned last)
{
    return (into & ~mask(first, last)) | rotate(value, shift, first, last);
}

using Fetch = std::array<std::uint32_t, 3>;

std::vector<VertexFetchReplayWrite> replay(const VertexFetchReplayInputs& in)
{
    const auto& records = in.records;
    require(records.size() % 4 == 0, "vertex_fetch_record_extent");
    require(records.size() / 4 <= kMaxRecords, "vertex_fetch_count");
    const unsigned count = static_cast<unsigned>(records.size() / 4);
    if (!count)
        return {};
    require(in.declaration.size() / 12 <= kMaxElements, "vertex_fetch_declaration_extent");
    require(in.streamStrides.size() <= kStreamStrides && in.templates.size() == count * std::size_t(12) && in.declaration.size() % 12 == 0 && in.swizzleTable.size() == 16 && in.formatTable.size() == 64,
            "vertex_fetch_input_extent");

    const unsigned elements = static_cast<unsigned>(in.declaration.size() / 12);
    const auto     record   = [&](unsigned i)
    {
        return word(records, i * 4);
    };
    std::vector<Fetch>    fetches(count);
    std::vector<unsigned> elementIndices(count), origin(count);
    std::iota(origin.begin(), origin.end(), 0U);
    for (unsigned i = 0; i < count; ++i)
    {
        const auto usage = rotate(record(i), 20, 28, 31), usageIndex = rotate(record(i), 16, 28, 31);
        unsigned   element = 0;
        while (element < elements && (in.declaration[element * 12 + 9] != usage || in.declaration[element * 12 + 10] != usageIndex))
            ++element;
        auto          w0 = word(in.templates, i * 12);
        const auto    w1 = word(in.templates, i * 12 + 4), w2 = word(in.templates, i * 12 + 8);
        std::uint32_t swizzle = 0, patched1 = 0, patched2 = 0;
        elementIndices[i] = element;
        if (element == elements)
        {
            // 0x826AD228: no element fetches k_8_8_8_8 at offset 0 of fetch
            // constant 95 with the stream 0 stride.
            require(!in.streamStrides.empty(), "vertex_fetch_stream_stride");
            w0       = insert(w0, 95, 20, 2, 11);
            patched1 = (w1 & 0xBFC0CFFF) | 0x60000;
            patched2 = in.streamStrides[0] | (w2 & 0x80000000);
            swizzle  = 0x9250 | 14;
        }
        else
        {
            const auto offset = element * 12;
            const auto stream = word(in.declaration, offset) >> 16;
            require(stream < in.streamStrides.size(), "vertex_fetch_stream_stride");
            const auto type = word(in.declaration, offset + 4);
            swizzle         = ((rotate(type, 22, 26, 28) | rotate(type, 16, 29, 31)) << 3) | rotate(type, 13, 29, 31);
            swizzle         = (((swizzle << 1) | (type & 0xFC00)) << 3) & 0xFFFF;
            if ((type & 0xC0) == 0x40)
                for (const auto shift : { 13U, 10U, 7U, 4U })
                    if ((swizzle & (7U << shift)) <= (3U << shift))
                        swizzle ^= 1U << shift;
            swizzle |= 14;
            const auto byteOffset    = word(in.declaration, offset) & 0xFFFF;
            patched2                 = rotate(byteOffset, 6, 1, 23) | in.streamStrides[stream] | (w2 & 0x80000000);
            const auto packedFetch   = (95U - stream) * 0x01560056U;
            const auto expandedFetch = insert(packedFetch, packedFetch, 11, 8, 12);
            w0                       = insert(w0, expandedFetch, 1, 5, 11);
            patched1                 = ((rotate(type, 12, 14, 19) | (type & 0x300)) << 4) | (w1 & 0xBFC0CFFF);
            w0                       = rotate(w0, 0, 5, 1);
        }
        const auto remap = [&](unsigned selector)
        {
            const auto index = selector * 2;
            const auto value = (std::uint32_t(in.swizzleTable[index]) << 8) | in.swizzleTable[index + 1];
            return value & swizzle;
        };
        auto v        = remap(rotate(patched1, 1, 28, 30) / 2);
        auto repeated = rotate(v, 29, 19, 31) | v;
        for (unsigned j = 0; j < 3; ++j)
            repeated = rotate(repeated, 29, 3, 31) | v;
        patched1    = insert(patched1, repeated, 31, 29, 31);
        v           = remap(rotate(patched1, 30, 28, 30) / 2);
        repeated    = rotate(v, 29, 19, 31) | v;
        repeated    = rotate(repeated, 29, 3, 31) | v;
        repeated    = rotate(repeated, 29, 3, 31) | v;
        auto result = rotate(v, 2, 14, 29) | rotate(repeated, 31, 1, 31);
        result      = insert(result, patched1, 0, 29, 25);
        v           = remap(rotate(result, 27, 28, 30) / 2);
        repeated    = rotate(v, 29, 19, 31) | v;
        repeated    = rotate(repeated, 29, 3, 31) | v;
        repeated    = rotate(repeated, 29, 3, 31) | v;
        patched1    = rotate(rotate(v, 3, 13, 28) | v, 2, 0, 29) | rotate(repeated, 31, 1, 31);
        patched1    = insert(patched1, result, 0, 26, 22);
        v           = remap(rotate(patched1, 24, 28, 30) / 2);
        repeated    = rotate(v, 3, 13, 28) | v;
        repeated    = rotate(repeated, 3, 0, 28) | v;
        result      = rotate(rotate(v, 29, 19, 31) | v, 31, 1, 31) | rotate(repeated, 2, 0, 29);
        patched1    = insert(result, patched1, 0, 23, 19);
        fetches[i]  = { w0, patched1, patched2 };
    }

    const auto fetchId = [](std::uint32_t w)
    {
        return rotate(w, 14, 25, 29) | rotate(w, 7, 30, 31);
    };
    const auto offsetOf = [](std::uint32_t w)
    {
        return static_cast<std::int32_t>(w << 1) >> 9;
    };
    const auto size = [&](const Fetch& f)
    {
        return in.formatTable[(f[1] >> 16) & 63];
    };
    const auto key = [](std::uint32_t w)
    {
        return rotate(insert(w, w, 25, 12, 13), 0, 7, 13);
    };
    for (unsigned open = 0; open < count;)
    {
        while (open < count && !(record(open) & 0x300000))
            ++open;
        auto close = open + 1;
        while (close < count && !(record(close) & 0x300000))
            ++close;
        if (close >= count)
            break;
        const auto   n      = close - open + 1;
        unsigned     passes = n - 1, bound = n;
        std::int64_t pinned = -1;
        // 0x826AD54C..0x826AD570: a closing 0x300000 record keeps its fetch out
        // of the sort and moves fetches sharing its id after the others.
        if ((record(close) & 0x300000) == 0x300000)
        {
            passes = n - 2;
            bound  = n - 1;
            pinned = fetchId(fetches[close][0]);
        }
        for (unsigned i = 0; i < passes; ++i)
            for (unsigned j = i + 1; j < bound; ++j)
            {
                auto&      a   = fetches[open + i];
                auto&      b   = fetches[open + j];
                const auto idA = fetchId(a[0]), idB = fetchId(b[0]);
                bool       swap = false;
                if (idA != idB)
                    swap = pinned == idA || (pinned != idB && idB > idA);
                else
                {
                    auto difference = offsetOf(a[2]) - offsetOf(b[2]);
                    if (!difference)
                        difference = int(size(a)) - int(size(b));
                    swap = difference > 0;
                }
                if (swap)
                {
                    std::swap(a, b);
                    std::swap(origin[open + i], origin[open + j]);
                }
            }
        // The coalescing comparisons are unsigned, as in the guest.
        for (unsigned anchor = open, i = open + 1; i <= close; ++i)
        {
            auto&      first  = fetches[anchor];
            auto&      second = fetches[i];
            const auto lower = static_cast<std::uint32_t>(offsetOf(first[2])), upper = static_cast<std::uint32_t>(offsetOf(second[2]));
            const auto span = std::uint32_t(size(second)) - lower + upper;
            if (key(first[0]) != key(second[0]) || lower > upper || span > 8)
            {
                anchor = i;
                continue;
            }
            first[0] = insert(first[0], std::max(span - 1, rotate(first[0], 5, 29, 31)), 27, 2, 4);
            second[1] |= 0x40000000;
        }
        open = close + 1;
    }

    std::vector<VertexFetchReplayWrite> writes(count);
    for (unsigned i = 0; i < count; ++i)
    {
        auto& write              = writes[i];
        write.slot               = record(i) & 0xFFF;
        write.sourceRecord       = origin[i];
        write.declarationElement = elementIndices[origin[i]] == elements ? kNoDeclarationElement : elementIndices[origin[i]];
        write.words              = fetches[i];
        require(write.slot < in.codeSlots, "vertex_fetch_code_extent");
    }
    return writes;
}

} // namespace

VertexFetchReplayPlan PlanVertexFetchReplay(const VertexFetchReplayInputs& inputs)
{
    VertexFetchReplayPlan plan;
    try
    {
        plan.writes = replay(inputs);
        plan.ok     = true;
    }
    catch (const Refusal& refusal)
    {
        plan.error = refusal.what();
    }
    return plan;
}

bool ReadVertexFetchReplayInputs(const GuestMemoryRead& read, const VertexFetchReplayRequest& request, VertexFetchReplaySource& source, std::string& error)
{
    source = {};
    error.clear();
    try
    {
        using Range = VertexFetchReplayRange;
        std::vector<Range> reads;
        // Addresses are summed in 64 bits. A range whose end reaches 2^32 is
        // refused as a conservative rule: the guest's 32-bit pointers wrap there.
        const auto fetch = [&](std::uint64_t address, std::uint64_t bytes, const char* reason)
        {
            require(address + bytes < kAddressEnd, "vertex_fetch_address_wrap");
            auto result = read(address, bytes, false);
            require(result.size() == bytes, reason);
            reads.push_back({ address, bytes });
            return std::vector<std::uint8_t>(result);
        };
        require(request.stackPointer >= kFrameBytes, "vertex_fetch_stack_unknown");
        auto&               in         = source.inputs;
        const std::uint64_t object     = request.shaderObject;
        const auto          relative   = word(fetch(object + (request.variant + 112ULL) * 8, 4, "vertex_fetch_object_unreadable"), 0);
        const auto          metadataAt = object + relative + 872;
        const auto          metadata   = fetch(metadataAt, 32, "vertex_fetch_metadata_unreadable");
        const auto          count      = word(metadata, 28);
        require(count <= kMaxRecords, "vertex_fetch_count");
        const auto          codeBytes   = word(metadata, 4);
        const std::uint64_t codeAddress = std::uint64_t(word(fetch(object + 32, 4, "vertex_fetch_object_unreadable"), 0)) + word(metadata, 0);
        const std::uint64_t codeEnd     = codeAddress + codeBytes;
        in.codeSlots                    = codeBytes / 12;
        source.codeAddress              = static_cast<std::uint32_t>(codeAddress);
        source.metadata                 = metadata;
        // Reject overlap with [sp-600, sp): the routine's prologue and each copy store there, and the guest rereads
        // records while copying. A copy aimed at its own scratch source is skipped. None of that is modeled.
        const std::uint64_t frameFirst = request.stackPointer - kFrameBytes;
        const auto          meets      = [](std::uint64_t first, std::uint64_t size, std::uint64_t otherFirst, std::uint64_t otherEnd)
        {
            return size && first < otherEnd && otherFirst < first + size;
        };
        const auto checkStack = [&]
        {
            for (const auto& range : reads)
                require(!meets(range.first, range.size, frameFirst, request.stackPointer), "vertex_fetch_input_overlaps_stack");
            require(!meets(codeAddress, codeBytes, frameFirst, request.stackPointer), "vertex_fetch_code_overlaps_stack");
        };
        // The guest returns on a zero count before it reads or writes anything
        // but its own frame: only the stack rule applies, not the code size or
        // address.
        if (!count)
        {
            checkStack();
            source.reads = reads;
            return true;
        }
        require(codeBytes % 12 == 0, "vertex_fetch_code_extent");
        require(codeEnd < kAddressEnd, "vertex_fetch_address_wrap");
        in.records          = fetch(metadataAt + (word(metadata, 24) + 9ULL) * 4, count * 4ULL, "vertex_fetch_records_unreadable");
        in.templates        = fetch(object + request.variant * 416ULL + 68, count * 12ULL, "vertex_fetch_templates_unreadable");
        const auto elements = word(fetch(request.declaration + 24ULL, 4, "vertex_fetch_declaration_unreadable"), 0);
        require(elements <= kMaxElements, "vertex_fetch_declaration_extent");
        if (elements)
            in.declaration = fetch(request.declaration + 52ULL, elements * 12ULL, "vertex_fetch_declaration_unreadable");
        in.streamStrides = fetch(request.streamStrides, kStreamStrides, "vertex_fetch_stream_stride_unreadable");
        in.swizzleTable  = fetch(kSwizzleAt, 16, "vertex_fetch_table_unreadable");
        in.formatTable   = fetch(kFormatAt, 64, "vertex_fetch_table_unreadable");
        checkStack();
        for (const auto& range : reads)
            require(!meets(range.first, range.size, codeAddress, codeEnd), "vertex_fetch_code_overlaps_input");
        source.reads = reads;
        return true;
    }
    catch (const Refusal& refusal)
    {
        source = {};
        error  = refusal.what();
        return false;
    }
}

} // namespace rerevved::gpu::guest_d3d
